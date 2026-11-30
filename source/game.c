// Port of prepareGame in engine/mounts.cjs: decides what to open and where
// it goes, then hands each section to the SD writer.
#include "game.h"
#include "mounts.h"

typedef struct {
    Candidate* v;
    size_t n, cap;
} Candidates;

static bool cands_push(Candidates* c, const Candidate* item) {
    if (c->n == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 8;
        Candidate* v = realloc(c->v, cap * sizeof(Candidate));
        if (!v) return false;
        c->v = v;
        c->cap = cap;
    }
    c->v[c->n++] = *item;
    return true;
}

// Records with the same ID and version, in first-seen order.
typedef struct {
    const Record** v;
    size_t n;
} Group;

static size_t make_groups(const Records* r, Group** out) {
    Group* groups = calloc(r->n ? r->n : 1, sizeof(Group));
    size_t n = 0;
    for (size_t i = 0; groups && i < r->n; i++) {
        Group* g = NULL;
        for (size_t j = 0; j < n; j++)
            if (groups[j].v[0]->title == r->v[i].title && groups[j].v[0]->version == r->v[i].version) g = &groups[j];
        if (!g) {
            g = &groups[n++];
            g->v = calloc(r->n, sizeof(Record*));
            if (!g->v) {
                n--;
                continue;
            }
        }
        g->v[g->n++] = &r->v[i];
    }
    *out = groups;
    return n;
}

static void free_groups(Group* g, size_t n) {
    for (size_t i = 0; i < n; i++) free(g[i].v);
    free(g);
}

typedef struct {
    char path[256];
    Section section;
    u8 program_index;
} Missing;

typedef struct {
    GameCtx g;
    Dumper* d;
    char root[64];
    GameParts p;
    u32 opened, failed, absent;
    bool update_program_ok[256][7];
    Missing missing[32];
    u32 missing_n;
    char report[8192];
    size_t report_n;
} Job;

static void report(Job* j, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(j->report + j->report_n, sizeof(j->report) - j->report_n, fmt, ap);
    va_end(ap);
    if (n > 0) j->report_n += (size_t)n < sizeof(j->report) - j->report_n ? (size_t)n : sizeof(j->report) - j->report_n - 1;
}

static bool is_cancel(Result rc) { return R_MODULE(rc) == OC_MODULE && R_DESCRIPTION(rc) == OcErr_Cancelled; }

// Opens one section from the first candidate that works and writes it out.
// *used_storage gets the storage it came from (0 when nothing opened).
static Result mount_view(void* ctx, const char* prefix, Section section, const Candidates* cands, bool allow_absent,
                         u8* used_storage) {
    Job* j = ctx;
    const char* name = g_section_names[section];
    *used_storage = 0;
    if (ui_poll_cancel()) return OC_ERR(OcErr_Cancelled);
    if (strstr(prefix, "updates") && section == SEC_ROMFS)
        oc_log("Opening %s/%s (this can take a LOT of time, it has not crashed)", prefix, name);
    else
        oc_log("Opening %s/%s", prefix, name);

    Mounted m;
    Source src;
    Result rc = 0, last = 0;
    bool mounted = false;
    for (size_t i = 0; i < cands->n; i++) {
        rc = mount_open(&j->g, &cands->v[i], section, &m, &src);
        if (R_SUCCEEDED(rc)) {
            mounted = true;
            break;
        }
        if (is_cancel(rc) || ui_poll_cancel()) return OC_ERR(OcErr_Cancelled);
        if (allow_absent && rc_is(rc, RC_PARTITION_NOT_FOUND)) {
            oc_log("  (not present)");
            j->absent++;
            *used_storage = src.storage;
            return 0;
        }
        last = rc;
    }

    const Candidate* first = &cands->v[0];
    if (!mounted) {
        if (first->kind == SEL_BASE && section == SEC_EXEFS && rc_is(last, RC_PARTITION_SIGNATURE_FAILED)) {
            oc_log("  Can't open this on its own, checking for an update...");
            if (j->missing_n < 32) {
                Missing* x = &j->missing[j->missing_n++];
                snprintf(x->path, sizeof(x->path), "%s/%s", prefix, name);
                x->section = section;
                x->program_index = first->content.program_index;
            }
            return 0;
        }
        char what[300];
        snprintf(what, sizeof(what), "Could not open %s/%s", prefix, name);
        log_rc(what, last);
        report(j, "FAILED  %s/%s  (0x%x %s)\n", prefix, name, last, rc_name(last));
        j->failed++;
        return 0;
    }
    *used_storage = src.storage;

    char outdir[FS_MAX_PATH];
    snprintf(outdir, sizeof(outdir), "%s%s/%s", j->root, prefix, name);
    char label[64];
    snprintf(label, sizeof(label), "%.60s", prefix + 1);
    j->d->label = label;

    const u64 errors_before = j->d->errors;
    if (m.is_storage) {
        bool requires_update = false;
        rc = dump_romfs(j->d, &m.st, m.size, outdir,
                        first->kind == SEL_BASE && src.content_type == CT_PROGRAM, &requires_update);
        if (R_SUCCEEDED(rc) && requires_update) {
            oc_log("  Empty RomFS header (sparse base program), checking for an update...");
            if (j->missing_n < 32) {
                Missing* x = &j->missing[j->missing_n++];
                snprintf(x->path, sizeof(x->path), "%s/%s", prefix, name);
                x->section = section;
                x->program_index = src.program_index;
            }
            mount_close(&m);
            return 0;
        }
    } else {
        rc = dump_filesystem(j->d, &m.fs, outdir);
    }
    mount_close(&m);
    j->d->label = NULL;
    if (is_cancel(rc)) return rc;

    if (R_FAILED(rc)) {
        log_rc("  Dump failed", rc);
        report(j, "FAILED  %s/%s  (0x%x %s)\n", prefix, name, rc, rc_name(rc));
        j->failed++;
    } else {
        const u64 errors = j->d->errors - errors_before;
        report(j, "%s  %s/%s%s\n", errors ? "PARTIAL" : "OK     ", prefix, name, errors ? "  (some files failed)" : "");
        j->opened++;
        if (src.selection == SEL_UPDATE && src.content_type == CT_PROGRAM)
            j->update_program_ok[src.program_index][section] = true;
    }
    return 0;
}

static const Section* sections_for(u8 type, int* n) {
    static const Section meta[] = { SEC_META }, program[] = { SEC_ROMFS, SEC_EXEFS, SEC_LOGO }, data[] = { SEC_ROMFS },
                         control[] = { SEC_CONTROL }, manual[] = { SEC_MANUAL }, legal[] = { SEC_LEGAL };
    switch (type) {
        case CT_META: *n = 1; return meta;
        case CT_PROGRAM: *n = 3; return program;
        case CT_DATA: *n = 1; return data;
        case CT_CONTROL: *n = 1; return control;
        case CT_HTML: *n = 1; return manual;
        case CT_LEGAL: *n = 1; return legal;
    }
    *n = 0;
    return NULL;
}

// Called for each section of each content of a package. prefix is the
// content's folder ("/base/program/0"). When the section opened, the callee
// sets *used_storage to its storage, and the later sections of that content
// keep to the same storage.
typedef Result (*SectionFn)(void* ctx, const char* prefix, Section section, const Candidates* cands,
                            bool allow_absent, u8* used_storage);

// Visits every section of every content of a package (one or more records
// of the same package on different storages).
static Result for_each_section(const char* prefix, const Candidates* in, SectionFn fn, void* ctx) {
    typedef struct { u8 index, type; Candidates c; } ContentGroup;
    ContentGroup groups[64];
    size_t ngroups = 0;
    memset(groups, 0, sizeof(groups));

    for (size_t i = 0; i < in->n; i++) {
        const Record* rec = in->v[i].rec;
        for (u32 k = 0; k < rec->content_count; k++) {
            const ContentRef* c = &rec->contents[k];
            if (c->type == CT_DELTA) continue; // not a filesystem
            ContentGroup* g = NULL;
            for (size_t x = 0; x < ngroups; x++)
                if (groups[x].index == c->program_index && groups[x].type == c->type) g = &groups[x];
            if (!g) {
                if (ngroups == 64) continue;
                g = &groups[ngroups++];
                g->index = c->program_index;
                g->type = c->type;
            }
            Candidate cand = in->v[i];
            cand.content = *c;
            cands_push(&g->c, &cand);
        }
    }

    Result rc = 0;
    for (size_t x = 0; x < ngroups && R_SUCCEEDED(rc); x++) {
        ContentGroup* g = &groups[x];
        char path[256];
        snprintf(path, sizeof(path), "%s/program/%u", prefix, g->index);
        // Program and data of one index would share a folder: split them.
        if (g->type == CT_PROGRAM || g->type == CT_DATA) {
            bool program = false, data = false;
            for (size_t y = 0; y < ngroups; y++) {
                if (groups[y].index != g->index) continue;
                program |= groups[y].type == CT_PROGRAM;
                data |= groups[y].type == CT_DATA;
            }
            if (program && data) strncat(path, g->type == CT_PROGRAM ? "/program" : "/data", sizeof(path) - strlen(path) - 1);
        }
        int nsec;
        const Section* secs = sections_for(g->type, &nsec);
        for (int s = 0; s < nsec && R_SUCCEEDED(rc); s++) {
            u8 used = 0;
            rc = fn(ctx, path, secs[s], &g->c,
                            g->type == CT_PROGRAM && (secs[s] == SEC_ROMFS || secs[s] == SEC_LOGO), &used);
            if (used) {
                // Keep the other sections on the same storage.
                size_t keep = 0;
                for (size_t y = 0; y < g->c.n; y++)
                    if (g->c.v[y].storage == used) g->c.v[keep++] = g->c.v[y];
                if (keep) g->c.n = keep;
            }
        }
    }
    for (size_t x = 0; x < ngroups; x++) free(groups[x].c.v);
    return rc;
}

enum { WALK_BASE = 1, WALK_UPDATES = 2, WALK_DLC = 4, WALK_DLC_UPDATES = 8, WALK_ALL = 15 };

typedef struct {
    // Called once per package, with one candidate per storage it is on.
    Result (*package)(void* ctx, const char* prefix, const Candidates* c);
    // A DLC update whose original DLC is not installed (may be NULL).
    void (*orphan)(void* ctx, const Record* patch);
    void* ctx;
} Walker;

// Visits the packages of a game, in dump order.
static Result walk_packages(const GameParts* p, int what, const Walker* w) {
    Group* groups;
    size_t n;
    Result rc = 0;

    // Base game
    if (what & WALK_BASE) {
        n = make_groups(&p->bases, &groups);
        if (!n) {
            free_groups(groups, n);
            oc_log("No installed base content was found");
            return OC_ERR(OcErr_NotFound);
        }
        Candidates c = {0};
        for (size_t i = 0; i < groups[0].n; i++) {
            const Candidate cand = { groups[0].v[i]->storage, SEL_BASE, groups[0].v[i], NULL, {{0}} };
            cands_push(&c, &cand);
        }
        rc = w->package(w->ctx, "/base", &c);
        free(c.v);
        free_groups(groups, n);
        if (R_FAILED(rc)) return rc;
    }

    // Updates
    if (what & WALK_UPDATES) {
        n = make_groups(&p->updates, &groups);
        for (size_t gi = 0; gi < n && R_SUCCEEDED(rc); gi++) {
            Candidates c = {0};
            for (size_t i = 0; i < groups[gi].n; i++) {
                const Candidate cand = { groups[gi].v[i]->storage, SEL_UPDATE, groups[gi].v[i], NULL, {{0}} };
                cands_push(&c, &cand);
            }
            char prefix[64];
            snprintf(prefix, sizeof(prefix), "/updates/%u", groups[gi].v[0]->version);
            rc = w->package(w->ctx, prefix, &c);
            free(c.v);
        }
        free_groups(groups, n);
        if (R_FAILED(rc)) return rc;
    }

    // DLC
    if (what & WALK_DLC) {
        n = make_groups(&p->dlc, &groups);
        for (size_t gi = 0; gi < n && R_SUCCEEDED(rc); gi++) {
            Candidates c = {0};
            for (size_t i = 0; i < groups[gi].n; i++) {
                const Candidate cand = { groups[gi].v[i]->storage, SEL_DLC, groups[gi].v[i], NULL, {{0}} };
                cands_push(&c, &cand);
            }
            char prefix[96];
            snprintf(prefix, sizeof(prefix), "/dlc/%016lX/%u/base", groups[gi].v[0]->title, groups[gi].v[0]->version);
            rc = w->package(w->ctx, prefix, &c);
            free(c.v);
        }
        free_groups(groups, n);
        if (R_FAILED(rc)) return rc;
    }

    // DLC updates
    if (what & WALK_DLC_UPDATES) {
        n = make_groups(&p->patches, &groups);
        for (size_t gi = 0; gi < n && R_SUCCEEDED(rc); gi++) {
            const Record* patch = groups[gi].v[0];
            // DLC records this update applies to
            const Record** picked = calloc(p->dlc.n ? p->dlc.n : 1, sizeof(Record*));
            size_t npicked = 0;
            for (size_t i = 0; picked && i < p->dlc.n; i++) {
                const Record* r = &p->dlc.v[i];
                if (r->title == patch->data_title && (!r->data_patch_title || r->data_patch_title == patch->title))
                    picked[npicked++] = r;
            }
            if (!npicked) {
                oc_log("No original DLC found for DLC update %016lX", patch->title);
                if (w->orphan) w->orphan(w->ctx, patch);
                free(picked);
                continue;
            }
            // Group the originals by version too.
            for (size_t a = 0; a < npicked && R_SUCCEEDED(rc); a++) {
                bool seen = false;
                for (size_t b = 0; b < a; b++) seen |= picked[b]->version == picked[a]->version;
                if (seen) continue;
                Candidates c = {0};
                for (size_t i = 0; i < groups[gi].n; i++)
                    for (size_t b = 0; b < npicked; b++) {
                        if (picked[b]->version != picked[a]->version) continue;
                        const Candidate cand = { groups[gi].v[i]->storage, SEL_DATAPATCH, groups[gi].v[i], picked[b], {{0}} };
                        cands_push(&c, &cand);
                    }
                char prefix[128];
                snprintf(prefix, sizeof(prefix), "/dlc/%016lX/%u/updates/%u", picked[a]->title, picked[a]->version, patch->version);
                rc = w->package(w->ctx, prefix, &c);
                free(c.v);
            }
            free(picked);
        }
        free_groups(groups, n);
    }
    return rc;
}

static Result discover_parts(u64 title, GameParts* p) {
    Result rc;
    if (R_FAILED(rc = discover_installed(title, META_APPLICATION, true, &p->bases)) ||
        R_FAILED(rc = discover_installed(title, META_PATCH, true, &p->updates)) ||
        R_FAILED(rc = discover_installed(title, META_ADDON, true, &p->dlc)) ||
        R_FAILED(rc = discover_installed(title, META_DATAPATCH, true, &p->patches)))
        return rc;
    oc_log("Found %zu base, %zu update, %zu DLC and %zu DLC update package(s).",
         p->bases.n, p->updates.n, p->dlc.n, p->patches.n);
    return 0;
}

static void free_parts(GameParts* p) {
    records_free(&p->bases);
    records_free(&p->updates);
    records_free(&p->dlc);
    records_free(&p->patches);
}

static Result dump_package(void* ctx, const char* prefix, const Candidates* c) {
    return for_each_section(prefix, c, mount_view, ctx);
}

static void dump_orphan(void* ctx, const Record* patch) {
    Job* j = ctx;
    report(j, "FAILED  DLC update %016lX  (original DLC is not installed)\n", patch->title);
    j->failed++;
}

static Result dump_parts(Job* j) {
    const Walker w = { dump_package, dump_orphan, j };
    Result rc = walk_packages(&j->p, WALK_BASE | WALK_UPDATES, &w);
    if (R_FAILED(rc)) return rc;

    // Base sections that only open through an update
    for (u32 i = 0; i < j->missing_n; i++) {
        const Missing* m = &j->missing[i];
        if (j->update_program_ok[m->program_index][m->section]) {
            oc_log("%s can't be dumped on its own; the update's copy was dumped instead.", m->path);
            report(j, "SPARSE  %s  (see the update's %s)\n", m->path, g_section_names[m->section]);
        } else {
            oc_log("%s can't be dumped on its own, and no update copy could be dumped.", m->path);
            report(j, "FAILED  %s  (needs its update)\n", m->path);
            j->failed++;
        }
    }

    return walk_packages(&j->p, WALK_DLC | WALK_DLC_UPDATES, &w);
}

Result dump_game(const Game* game, Dumper* d) {
    Job* j = calloc(1, sizeof(Job));
    if (!j) return OC_ERR(OcErr_NoMemory);
    j->d = d;
    snprintf(j->root, sizeof(j->root), DUMP_ROOT "/%016lX", game->title);
    d->bytes = d->files = d->errors = 0;
    d->start_tick = armGetSystemTick();

    oc_log("Dumping %s [%016lX] to sdmc:%s", game->name[0] ? game->name : "Unknown title", game->title, j->root);
    Result rc;
    if (R_FAILED(rc = discover_parts(game->title, &j->p))) {
        log_rc("List installed content", rc);
        goto done;
    }

    if (R_FAILED(rc = dump_mkdirs(d, j->root))) {
        log_rc("Create the dump folder", rc);
        goto done;
    }
    game_ctx_init(&j->g, game->title, &j->p.updates);
    rc = dump_parts(j);
    game_ctx_free(&j->g);

    const double secs = armTicksToNs(armGetSystemTick() - d->start_tick) / 1e9;
    const double mib = d->bytes / (1024.0 * 1024.0);
    if (R_MODULE(rc) == OC_MODULE && R_DESCRIPTION(rc) == OcErr_Cancelled) oc_log("Cancelled.");
    oc_log("Done: %u section(s) dumped, %u failed, %u not present; %lu files, %.1f MiB in %.0f s (%lu file errors).",
         j->opened, j->failed, j->absent, d->files, mib, secs, d->errors);

    {
        char* info = malloc(sizeof(j->report) + 1024);
        if (info) {
            snprintf(info, sizeof(j->report) + 1024,
                     "Title: %s\nTitle ID: %016lX\nDumped by " APP_NAME " " APP_VERSION "\n"
                     "Sections: %u dumped, %u failed, %u not present\nFiles: %lu (%lu errors), %.1f MiB\n%s\n%s",
                     game->name[0] ? game->name : "Unknown title", game->title, j->opened, j->failed, j->absent,
                     d->files, d->errors, mib, R_FAILED(rc) ? "Result: stopped early\n" : "", j->report);
            char path[FS_MAX_PATH];
            snprintf(path, sizeof(path), "%s/dump-info.txt", j->root);
            dump_text(d, path, info);
            free(info);
        }
    }

done:
    free_parts(&j->p);
    free(j);
    return rc;
}

// ---------------------------------------------------------------- browsing

static Result tree_section(void* ctx, const char* prefix, Section section, const Candidates* cands, bool allow_absent,
                           u8* used_storage) {
    GameTree* t = ctx;
    *used_storage = 0;
    if (!cands->n) return 0;
    if (t->nviews == t->cap) {
        const size_t cap = t->cap ? t->cap * 2 : 16;
        GameView* v = realloc(t->views, cap * sizeof(GameView));
        if (!v) return OC_ERR(OcErr_NoMemory);
        t->views = v;
        t->cap = cap;
    }
    GameView* v = &t->views[t->nviews];
    memset(v, 0, sizeof(*v));
    snprintf(v->path, sizeof(v->path), "%s/%s", prefix, g_section_names[section]);
    v->section = section;
    v->allow_absent = allow_absent;
    if (!(v->cands = malloc(cands->n * sizeof(Candidate)))) return OC_ERR(OcErr_NoMemory);
    memcpy(v->cands, cands->v, cands->n * sizeof(Candidate));
    v->ncands = cands->n;
    t->nviews++;
    return 0;
}

static Result tree_package(void* ctx, const char* prefix, const Candidates* c) {
    return for_each_section(prefix, c, tree_section, ctx);
}

Result game_tree_open(const Game* game, GameTree** out) {
    *out = NULL;
    GameTree* t = calloc(1, sizeof(GameTree));
    if (!t) return OC_ERR(OcErr_NoMemory);
    t->title = game->title;
    snprintf(t->root, sizeof(t->root), DUMP_ROOT "/%016lX", game->title);
    Result rc = discover_parts(game->title, &t->p);
    if (R_SUCCEEDED(rc)) {
        game_ctx_init(&t->g, game->title, &t->p.updates);
        t->ctx_ready = true;
        const Walker w = { tree_package, NULL, t };
        rc = walk_packages(&t->p, WALK_ALL, &w);
    }
    if (R_FAILED(rc)) {
        game_tree_close(t);
        return rc;
    }
    *out = t;
    return 0;
}

void game_tree_close(GameTree* t) {
    if (!t) return;
    for (size_t i = 0; i < t->nviews; i++) free(t->views[i].cands);
    free(t->views);
    if (t->ctx_ready) game_ctx_free(&t->g);
    free_parts(&t->p);
    free(t);
}

Result game_view_open(GameTree* t, const GameView* v, Mounted* m, Source* src) {
    Result rc = OC_ERR(OcErr_NotFound);
    for (size_t i = 0; i < v->ncands; i++) {
        rc = mount_open(&t->g, &v->cands[i], v->section, m, src);
        if (R_SUCCEEDED(rc)) return 0;
        if (is_cancel(rc) || ui_poll_cancel()) return OC_ERR(OcErr_Cancelled);
        if (v->allow_absent && rc_is(rc, RC_PARTITION_NOT_FOUND)) return rc;
    }
    return rc;
}
