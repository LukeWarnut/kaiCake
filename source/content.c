// Installed content discovery through ncm. Port of engine/content.cjs.
#include "content.h"
#include "services.h"
#include <strings.h>
#include <zlib.h>

static const u8 g_storages[] = { NcmStorageId_BuiltInUser, NcmStorageId_SdCard, NcmStorageId_GameCard };

const char* storage_name(u8 storage) {
    switch (storage) {
        case NcmStorageId_None: return "None";
        case NcmStorageId_Host: return "Host";
        case NcmStorageId_GameCard: return "Game card";
        case NcmStorageId_BuiltInSystem: return "System";
        case NcmStorageId_BuiltInUser: return "Internal";
        case NcmStorageId_SdCard: return "SD";
    }
    return "?";
}

void records_free(Records* r) {
    for (size_t i = 0; i < r->n; i++) free(r->v[i].contents);
    free(r->v);
    memset(r, 0, sizeof(*r));
}

static Record* records_push(Records* r) {
    if (r->n == r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 16;
        Record* v = realloc(r->v, cap * sizeof(Record));
        if (!v) return NULL;
        r->v = v;
        r->cap = cap;
    }
    Record* rec = &r->v[r->n++];
    memset(rec, 0, sizeof(*rec));
    return rec;
}

static Result ncm_open(u32 cmd, u8 storage, Service* out) {
    Service* ncm;
    Result rc = service_get("ncm", &ncm);
    if (R_FAILED(rc)) return rc;
    return serviceDispatchIn(ncm, cmd, storage, .out_num_objects = 1, .out_objects = out);
}

static Result db_latest_key(Service* db, u64 id, u8 key[16]) {
    return serviceDispatchInOut(db, 6, id, *(u8(*)[16])key);
}

static Result db_read_meta(Service* db, const u8 key[16], u8** out, u64* out_size) {
    u8 k[16];
    memcpy(k, key, 16);
    u64 size = 0;
    Result rc = serviceDispatchInOut(db, 10, k, size);
    if (R_FAILED(rc)) return rc;
    if (size < 8 || size > 0x1000000) return OC_ERR(OcErr_Invalid);
    u8* buf = malloc(size);
    if (!buf) return OC_ERR(OcErr_NoMemory);
    u64 got = 0;
    rc = serviceDispatchInOut(db, 1, k, got,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { buf, size } });
    if (R_FAILED(rc)) {
        free(buf);
        return rc;
    }
    *out = buf;
    *out_size = size;
    return 0;
}

typedef struct {
    Service* db;
    u8 meta_type;
    u64 app;
    u8 storage;
    Records* found;
} ListCtx;

static Record* find_title(Records* r, u64 title) {
    for (size_t i = 0; i < r->n; i++)
        if (r->v[i].title == title) return &r->v[i];
    return NULL;
}

static Result note_key(ListCtx* c, const u8 key[16]) {
    const u64 id = rd64(key);
    const u32 version = rd32(key + 8);
    Record* rec = find_title(c->found, id);
    if (rec && version <= rec->version) return 0;
    if (!rec && !(rec = records_push(c->found))) return OC_ERR(OcErr_NoMemory);
    rec->title = id;
    rec->version = version;
    rec->storage = c->storage;
    memcpy(rec->key, key, 16);
    return 0;
}

static Result list_range(ListCtx* c, u64 min, u64 max) {
    const struct { u8 type; u8 install_type; u8 pad[6]; u64 id, min, max; } in = { c->meta_type, 0, {0}, c->app, min, max };
    struct { s32 total, written; } out = {0};
    u8 keys[32 * 16];
    Result rc = serviceDispatchInOut(c->db, 5, in, out,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { keys, sizeof(keys) } });
    if (R_FAILED(rc)) return rc;
    if (out.written < 0 || out.written > 32) return OC_ERR(OcErr_Invalid);
    for (s32 i = 0; i < out.written; i++)
        if (R_FAILED(rc = note_key(c, keys + i * 16))) return rc;
    if (out.total <= out.written) return 0;

    // A lot of packages: split the ID range until each part fits.
    if (min == max) {
        u8 key[16];
        if (R_FAILED(rc = db_latest_key(c->db, min, key))) return rc;
        Record* rec = find_title(c->found, min);
        if (!rec && !(rec = records_push(c->found))) return OC_ERR(OcErr_NoMemory);
        rec->title = min;
        rec->version = rd32(key + 8);
        rec->storage = c->storage;
        memcpy(rec->key, key, 16);
        return 0;
    }
    const u64 mid = min + (max - min) / 2;
    if (R_FAILED(rc = list_range(c, min, mid))) return rc;
    return list_range(c, mid + 1, max);
}

static int content_cmp(const void* a, const void* b) {
    const ContentRef* x = a;
    const ContentRef* y = b;
    if (x->program_index != y->program_index) return (int)x->program_index - (int)y->program_index;
    return (int)x->type - (int)y->type;
}

// Reads a package's content list. Returns false when the package belongs to another application.
static Result load_contents(Service* db, u64 app, u8 meta_type, Record* rec, bool* keep) {
    u8* meta;
    u64 size;
    *keep = true;
    Result rc = db_read_meta(db, rec->key, &meta, &size);
    if (R_FAILED(rc)) return rc;

    const u16 ext = rd16(meta);
    const u16 count = rd16(meta + 2);
    if (8 + (u64)ext + (u64)count * 24 > size) {
        free(meta);
        return OC_ERR(OcErr_Invalid);
    }
    rec->contents = calloc(count ? count : 1, sizeof(ContentRef));
    if (!rec->contents) {
        free(meta);
        return OC_ERR(OcErr_NoMemory);
    }
    for (u16 i = 0; i < count; i++) {
        const u8* info = meta + 8 + ext + i * 24;
        ContentRef* c = &rec->contents[i];
        memcpy(c->id, info, 16);
        c->attributes = info[21] & 15;
        c->type = info[22];
        c->program_index = info[23];
    }
    rec->content_count = count;
    qsort(rec->contents, count, sizeof(ContentRef), content_cmp);

    if (meta_type == META_ADDON || meta_type == META_DATAPATCH) {
        const u32 at = meta_type == META_ADDON ? 8 : 16;
        if (at + 8 > 8 + (u64)ext || rd64(meta + at) != app) *keep = false;
    }
    if (*keep && meta_type == META_DATAPATCH && ext >= 8) rec->data_title = rd64(meta + 8);
    if (*keep && meta_type == META_ADDON && ext >= 0x18) rec->data_patch_title = rd64(meta + 24);
    free(meta);
    return 0;
}

static int record_cmp(const void* a, const void* b) {
    const Record* x = a;
    const Record* y = b;
    if (x->version != y->version) return x->version > y->version ? -1 : 1;
    if (x->title != y->title) return x->title < y->title ? -1 : 1;
    return (int)x->storage - (int)y->storage;
}

Result discover_installed(u64 app_title, u8 meta_type, bool load, Records* out) {
    memset(out, 0, sizeof(*out));
    for (size_t s = 0; s < sizeof(g_storages); s++) {
        const u8 storage = g_storages[s];
        Service db;
        Result rc = ncm_open(5, storage, &db);
        if (R_FAILED(rc)) {
            if (rc_is(rc, RC_SD_DB_NOT_ACTIVE) || rc_is(rc, RC_GC_DB_NOT_ACTIVE)) continue;
            records_free(out);
            return rc;
        }
        Records found = {0};
        ListCtx c = { &db, meta_type, app_title, storage, &found };
        rc = list_range(&c, 0, UINT64_MAX);
        if (R_SUCCEEDED(rc) && load && (meta_type != META_APPLICATION || app_title != 0)) {
            for (size_t i = 0; i < found.n && R_SUCCEEDED(rc);) {
                bool keep;
                rc = load_contents(&db, app_title, meta_type, &found.v[i], &keep);
                if (R_SUCCEEDED(rc) && !keep) {
                    free(found.v[i].contents);
                    found.v[i] = found.v[--found.n];
                    continue;
                }
                i++;
            }
        }
        serviceClose(&db);
        if (R_FAILED(rc)) {
            records_free(&found);
            if (rc_is(rc, RC_SD_DB_NOT_ACTIVE) || rc_is(rc, RC_GC_DB_NOT_ACTIVE)) continue;
            records_free(out);
            return rc;
        }
        for (size_t i = 0; i < found.n; i++) {
            Record* r = records_push(out);
            if (!r) {
                records_free(&found);
                records_free(out);
                return OC_ERR(OcErr_NoMemory);
            }
            *r = found.v[i];
        }
        free(found.v);
    }
    if (out->n) qsort(out->v, out->n, sizeof(Record), record_cmp);
    return 0;
}

Result resolve_content(u64 app, u8 storage, Selection kind, const Record* rec,
                       const ContentRef* content, u8 content_type, Source* out) {
    memset(out, 0, sizeof(*out));
    Service db, store;
    Result rc = ncm_open(5, storage, &db);
    if (R_FAILED(rc)) return rc;

    u8 key[16];
    if (rec) {
        memcpy(key, rec->key, 16);
        memcpy(key, &rec->title, 8);
        memcpy(key + 8, &rec->version, 4);
        key[12] = kind == SEL_DATAPATCH ? META_DATAPATCH : kind == SEL_DLC ? META_ADDON
                : kind == SEL_UPDATE ? META_PATCH : META_APPLICATION;
    } else if (R_FAILED(rc = db_latest_key(&db, app, key))) {
        goto done_db;
    }

    if (rec && kind != SEL_BASE) {
        u64 owner = 0;
        if (R_FAILED(rc = serviceDispatchInOut(&db, 22, key, owner))) goto done_db;
        if (owner != app) {
            oc_log("Selected content %016lX belongs to another application", rec->title);
            rc = OC_ERR(OcErr_Mismatch);
            goto done_db;
        }
    }

    if (content) {
        memcpy(out->content_id, content->id, 16);
        out->attributes = content->attributes;
        out->program_index = content->program_index;
        content_type = content->type;
    } else {
        struct { u8 type; u8 pad[7]; u8 key[16]; } req = { content_type, {0}, {0} };
        memcpy(req.key, key, 16);
        if (R_FAILED(rc = serviceDispatchInOut(&db, 3, req, out->content_id))) goto done_db;
        u8 info[0x18];
        if (R_FAILED(rc = serviceDispatchInOut(&db, 24, req, info))) goto done_db;
        out->attributes = info[21] & 15;
        out->program_index = info[23];
    }
    serviceClose(&db);

    if (R_FAILED(rc = ncm_open(4, storage, &store))) return rc;
    char path[0x300 + 1] = {0};
    rc = serviceDispatchIn(&store, 8, out->content_id,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_Out | SfBufferAttr_FixedSize },
        .buffers = { { path, 0x300 } });
    serviceClose(&store);
    if (R_FAILED(rc)) return rc;
    path[0x300] = 0;

    snprintf(out->path, sizeof(out->path), "%s", path);
    out->storage = storage;
    out->content_type = content_type;
    out->version = rd32(key + 8);
    out->meta_type = key[12];
    memcpy(out->meta_key, key, 16);
    out->application_title = app;
    out->content_title = rec ? rec->title : app;
    out->selection = kind;
    if (kind == SEL_DLC && rec) out->data_patch_title = rec->data_patch_title;
    if (kind == SEL_DATAPATCH && rec) out->data_title = rec->data_title;

    if (R_SUCCEEDED(root_get_program_id(out->path, out->attributes, &out->runtime_program_id)))
        out->has_runtime_program_id = true;
    return 0;

done_db:
    serviceClose(&db);
    return rc;
}

Result find_original_content(u64 app, Source* out) {
    for (size_t s = 0; s < sizeof(g_storages); s++) {
        Result rc = resolve_content(app, g_storages[s], SEL_BASE, NULL, NULL, CT_PROGRAM, out);
        if (R_SUCCEEDED(rc)) return 0;
        if (!rc_is(rc, RC_CONTENT_META_NOT_FOUND) && !rc_is(rc, RC_SD_DB_NOT_ACTIVE) &&
            !rc_is(rc, RC_GC_DB_NOT_ACTIVE))
            return rc;
    }
    oc_log("No installed base Program content was found for %016lX", app);
    return OC_ERR(OcErr_NotFound);
}

// ---- Display names ----

static void clean_name(char* s) {
    char* w = s;
    bool space = true;
    for (char* r = s; *r; r++) {
        unsigned char c = (unsigned char)*r;
        if (c < 0x20 || c == 0x7f) c = ' ';
        if (c == ' ') {
            if (!space) *w++ = ' ';
            space = true;
        } else {
            *w++ = (char)c;
            space = false;
        }
    }
    while (w > s && w[-1] == ' ') w--;
    *w = 0;
}

static bool nacp_name(const u8* nacp, char out[0x201]) {
    const u8* titles = nacp;
    size_t titles_size = 0x3000;
    u8* inflated = NULL;

    if (nacp[0x3215] == 1) {
        const u16 size = rd16(nacp);
        if (size > 0x3000 - 2) return false;
        inflated = malloc(32 * 0x300);
        if (!inflated) return false;
        z_stream zs = {0};
        if (inflateInit2(&zs, -15) != Z_OK) {
            free(inflated);
            return false;
        }
        zs.next_in = (Bytef*)(nacp + 2);
        zs.avail_in = size;
        zs.next_out = inflated;
        zs.avail_out = 32 * 0x300;
        int z = inflate(&zs, Z_FINISH);
        titles_size = zs.total_out;
        inflateEnd(&zs);
        if (z != Z_STREAM_END && z != Z_OK && z != Z_BUF_ERROR) {
            free(inflated);
            return false;
        }
        titles = inflated;
    }

    bool found = false;
    for (size_t i = 0; i + 0x300 <= titles_size && !found; i += 0x300) {
        char name[0x201];
        memcpy(name, titles + i, 0x200);
        name[0x200] = 0;
        clean_name(name);
        if (name[0]) {
            memcpy(out, name, sizeof(name));
            found = true;
        }
    }
    free(inflated);
    return found;
}

static bool control_name(Game* g) {
    for (u32 i = 0; i < g->storage_count; i++) {
        Source src;
        if (R_FAILED(resolve_content(g->title, g->storages[i], SEL_BASE, NULL, NULL, CT_CONTROL, &src))) continue;
        FsFileSystem fs;
        if (R_FAILED(root_open_filesystem(src.path, src.attributes, 3, g->title, &fs))) continue;
        FsFile f;
        bool ok = false;
        if (R_SUCCEEDED(fsFsOpenFile(&fs, "/control.nacp", FsOpenMode_Read, &f))) {
            s64 size = 0;
            u8* nacp = malloc(0x4000);
            u64 got = 0;
            if (nacp && R_SUCCEEDED(fsFileGetSize(&f, &size)) && size >= 0x4000 &&
                R_SUCCEEDED(fsFileRead(&f, 0, nacp, 0x4000, 0, &got)) && got == 0x4000)
                ok = nacp_name(nacp, g->name);
            free(nacp);
            fsFileClose(&f);
        }
        fsFsClose(&fs);
        if (ok) return true;
    }
    return false;
}

static int game_cmp(const void* a, const void* b) {
    const Game* x = a;
    const Game* y = b;
    if (!x->name[0] != !y->name[0]) return x->name[0] ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    if (c) return c;
    return x->title < y->title ? -1 : x->title > y->title;
}

Result discover_games(Game** out, size_t* count) {
    *out = NULL;
    *count = 0;
    oc_log("Getting games list...");
    Records apps;
    Result rc = discover_installed(0, META_APPLICATION, false, &apps);
    if (R_FAILED(rc)) return rc;

    Game* games = calloc(apps.n ? apps.n : 1, sizeof(Game));
    size_t n = 0;
    if (!games) {
        records_free(&apps);
        return OC_ERR(OcErr_NoMemory);
    }
    for (size_t i = 0; i < apps.n; i++) {
        Game* g = NULL;
        for (size_t j = 0; j < n; j++)
            if (games[j].title == apps.v[i].title) g = &games[j];
        if (!g) {
            g = &games[n++];
            g->title = apps.v[i].title;
        }
        bool have = false;
        for (u32 s = 0; s < g->storage_count; s++) have |= g->storages[s] == apps.v[i].storage;
        if (!have && g->storage_count < 3) g->storages[g->storage_count++] = apps.v[i].storage;
    }
    records_free(&apps);

    // Names from ns's application control data.
    Service* ns = NULL;
    if (R_FAILED(service_get("ns:ro", &ns)) && R_FAILED(service_get("ns:am2", &ns))) ns = NULL;
    Service control;
    bool control_open = false;
    if (ns) {
        rc = serviceDispatch(ns, 7989, .out_num_objects = 1, .out_objects = &control);
        if (R_SUCCEEDED(rc)) control_open = true;
        else log_rc("Open read-only application names", rc);
    }
    if (control_open) {
        const size_t size = 0x24000;
        u8* buf = malloc(size);
        for (size_t i = 0; buf && i < n; i++) {
            const struct { u8 source; u8 pad[7]; u64 app; } in = { 1, {0}, games[i].title };
            u32 written = 0;
            rc = serviceDispatchInOut(&control, 0, in, written,
                .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                .buffers = { { buf, size } });
            if (R_SUCCEEDED(rc)) nacp_name(buf, games[i].name);
        }
        free(buf);
        serviceClose(&control);
    }
    for (size_t i = 0; i < n; i++) {
        if (!games[i].name[0]) control_name(&games[i]);
        // storages sorted ascending
        for (u32 a = 0; a < games[i].storage_count; a++)
            for (u32 b = a + 1; b < games[i].storage_count; b++)
                if (games[i].storages[b] < games[i].storages[a]) {
                    u8 t = games[i].storages[a];
                    games[i].storages[a] = games[i].storages[b];
                    games[i].storages[b] = t;
                }
    }
    qsort(games, n, sizeof(Game), game_cmp);
    *out = games;
    *count = n;
    return 0;
}
