// File browser: shows a game's sections in the same layout as a full dump
// (base/program/0/romfs/...), opens a section when the user enters it, and
// dumps the file under the cursor when the user presses A.
#include "browse.h"
#include "game.h"
#include <strings.h>

extern PadState g_pad;

#define ROWS 34
#define NAME_COLS 64

typedef struct {
    const char* name;
    bool owned; // name was allocated for this listing
    bool dir;
    s64 size;
    s64 index; // view, RomFS directory or RomFS file index; -1 when unused
} Entry;

typedef struct {
    const Game* game;
    GameTree* t;
    Dumper* d;

    char vpath[256]; // place in the dump layout above the sections ("" is the top)

    // The open section, when view >= 0.
    s64 view;
    Mounted m;
    bool romfs; // m is a RomFS image and rx is its index
    RomfsIndex rx;
    s32 rdir;               // RomFS: current directory, -1 for the root
    char fsdir[FS_MAX_PATH]; // filesystem: current directory, "" for the root
    char outdir[FS_MAX_PATH];

    Entry* e;
    size_t n, cap;
    size_t cursor, top;
    size_t saved[64]; // cursor of each parent level
    size_t depth;
    char msg[2][256];
} Browser;

// ---------------------------------------------------------------- listing

static void clear_entries(Browser* b) {
    for (size_t i = 0; i < b->n; i++)
        if (b->e[i].owned) free((char*)b->e[i].name);
    b->n = 0;
}

static bool add_entry(Browser* b, const char* name, bool copy, bool dir, s64 size, s64 index) {
    if (b->n == b->cap) {
        const size_t cap = b->cap ? b->cap * 2 : 64;
        Entry* e = realloc(b->e, cap * sizeof(Entry));
        if (!e) return false;
        b->e = e;
        b->cap = cap;
    }
    const char* s = copy ? strdup(name) : name;
    if (!s) return false;
    b->e[b->n++] = (Entry){ s, copy, dir, size, index };
    return true;
}

static int entry_cmp(const void* a, const void* b) {
    const Entry* x = a;
    const Entry* y = b;
    if (x->dir != y->dir) return x->dir ? -1 : 1;
    const int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

// Above the sections: the next part of each view path below vpath, in dump
// order. A part that ends a view path opens that view.
static void list_layout(Browser* b) {
    const size_t len = strlen(b->vpath);
    for (size_t i = 0; i < b->t->nviews; i++) {
        const char* p = b->t->views[i].path;
        if (strncmp(p, b->vpath, len) || p[len] != '/') continue;
        const char* rest = p + len + 1;
        const char* slash = strchr(rest, '/');
        char part[256];
        snprintf(part, sizeof(part), "%.*s", slash ? (int)(slash - rest) : (int)strlen(rest), rest);
        bool seen = false;
        for (size_t k = 0; k < b->n && !seen; k++) seen = !strcmp(b->e[k].name, part);
        if (!seen) add_entry(b, part, true, true, -1, slash ? -1 : (s64)i);
    }
}

static void list_romfs(Browser* b) {
    const RomfsIndex* x = &b->rx;
    for (size_t i = 0; i < x->ndirs; i++)
        if (x->dirs[i].parent == b->rdir) add_entry(b, strrchr(x->names + x->dirs[i].path, '/') + 1, false, true, -1, i);
    for (size_t i = 0; i < x->nfiles; i++)
        if (x->files[i].parent == b->rdir)
            add_entry(b, strrchr(x->names + x->files[i].path, '/') + 1, false, false, x->files[i].size, i);
}

static void list_fs(Browser* b) {
    FsDir dir;
    const char* path = b->fsdir[0] ? b->fsdir : "/";
    Result rc = fsFsOpenDirectory(&b->m.fs, path, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
    if (R_FAILED(rc)) {
        snprintf(b->msg[0], sizeof(b->msg[0]), "Could not open this folder: 0x%x (%s)", rc, rc_name(rc));
        return;
    }
    FsDirectoryEntry* entries = malloc(32 * sizeof(FsDirectoryEntry));
    for (;;) {
        s64 n = 0;
        if (!entries || R_FAILED(rc = fsDirRead(&dir, &n, 32, entries)) || n <= 0) break;
        for (s64 i = 0; i < n; i++) {
            entries[i].name[sizeof(entries[i].name) - 1] = 0;
            add_entry(b, entries[i].name, true, entries[i].type == FsDirEntryType_Dir, entries[i].file_size, -1);
        }
    }
    if (R_FAILED(rc)) snprintf(b->msg[0], sizeof(b->msg[0]), "Could not read this folder: 0x%x (%s)", rc, rc_name(rc));
    free(entries);
    fsDirClose(&dir);
}

static void relist(Browser* b) {
    clear_entries(b);
    if (b->view < 0) list_layout(b);
    else if (b->romfs) list_romfs(b);
    else list_fs(b);
    if (b->view >= 0) qsort(b->e, b->n, sizeof(Entry), entry_cmp);
    b->cursor = b->top = 0;
}

// ---------------------------------------------------------------- drawing

static void size_text(char* out, size_t size, s64 bytes) {
    if (bytes < 1024) snprintf(out, size, "%ld B", (long)bytes);
    else if (bytes < 1024 * 1024) snprintf(out, size, "%.1f KiB", bytes / 1024.0);
    else if (bytes < 1024LL * 1024 * 1024) snprintf(out, size, "%.1f MiB", bytes / (1024.0 * 1024.0));
    else snprintf(out, size, "%.2f GiB", bytes / (1024.0 * 1024.0 * 1024.0));
}

// The current place, as a path in the dump folder.
static void where(const Browser* b, char* out, size_t size) {
    if (b->view < 0) snprintf(out, size, "%s/", b->vpath);
    else if (b->romfs)
        snprintf(out, size, "%s%s/", b->t->views[b->view].path, b->rdir < 0 ? "" : b->rx.names + b->rx.dirs[b->rdir].path);
    else snprintf(out, size, "%s%s/", b->t->views[b->view].path, b->fsdir);
}

// Fits text in cols columns, keeping its end when keep_end is set.
static void fit(char* out, size_t size, const char* in, int cols, bool keep_end) {
    char a[FS_MAX_PATH + 256];
    ascii_text(a, sizeof(a), in);
    const int len = (int)strlen(a);
    if (len <= cols) snprintf(out, size, "%s", a);
    else if (keep_end) snprintf(out, size, "...%s", a + len - (cols - 3));
    else snprintf(out, size, "%.*s...", cols - 3, a);
}

static void draw(Browser* b) {
    char line[FS_MAX_PATH + 256], text[FS_MAX_PATH + 256];
    printf("\x1b[2J\x1b[1;1H");
    ascii_text(text, sizeof(text), b->game->name[0] ? b->game->name : "Unknown title");
    printf(APP_NAME " - browse %.50s [%016lX]\n", text, b->game->title);
    where(b, line, sizeof(line));
    fit(text, sizeof(text), line, 72, true);
    printf("Folder: %s\n", text);
    printf("--------------------------------------------------------------------------------\n");
    if (!b->n) printf("  (empty)\n");
    for (size_t i = b->top; i < b->n && i < b->top + ROWS; i++) {
        const Entry* e = &b->e[i];
        char name[FS_MAX_PATH + 256], size[24] = "";
        snprintf(line, sizeof(line), "%s%s", e->name, e->dir ? "/" : "");
        fit(name, sizeof(name), line, NAME_COLS, false);
        if (!e->dir) size_text(size, sizeof(size), e->size);
        printf("%s %-*s %12s\n", i == b->cursor ? ">" : " ", NAME_COLS, name, size);
    }
    printf("\x1b[%d;1H", ROWS + 5);
    printf("--------------------------------------------------------------------------------\n");
    printf("A: open folder / dump file   B: back   +: exit\n");
    for (int i = 0; i < 2; i++) {
        fit(text, sizeof(text), b->msg[i], 79, true);
        printf("%s\n", text);
    }
    consoleUpdate(NULL);
}

// Clears the message rows and leaves the console cursor on the first, for
// progress and log lines during a slow step.
static void busy(const char* fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("\x1b[%d;1H\x1b[2K\x1b[%d;1H\x1b[2K\x1b[%d;1H", ROWS + 7, ROWS + 8, ROWS + 7);
    oc_log("%s", line);
}

// ---------------------------------------------------------------- actions

static bool is_cancel(Result rc) { return R_MODULE(rc) == OC_MODULE && R_DESCRIPTION(rc) == OcErr_Cancelled; }

static void close_view(Browser* b) {
    if (b->view < 0) return;
    if (b->romfs) romfs_index_free(&b->rx);
    mount_close(&b->m);
    b->romfs = false;
    b->view = -1;
}

static bool open_view(Browser* b, size_t index) {
    const GameView* v = &b->t->views[index];
    if (strstr(v->path, "/updates/") && v->section == SEC_ROMFS)
        busy("Opening %s (this can take a LOT of time, it has not crashed)", v->path + 1);
    else
        busy("Opening %s", v->path + 1);

    Source* src = calloc(1, sizeof(Source));
    if (!src) return false;
    ui_reset_cancel();
    Result rc = game_view_open(b->t, v, &b->m, src);
    const bool base = v->cands[0].kind == SEL_BASE;
    if (R_FAILED(rc)) {
        if (is_cancel(rc)) snprintf(b->msg[0], sizeof(b->msg[0]), "Cancelled.");
        else if (v->allow_absent && rc_is(rc, RC_PARTITION_NOT_FOUND))
            snprintf(b->msg[0], sizeof(b->msg[0]), "%s is not present in this content.", v->path + 1);
        else if (base && rc_is(rc, RC_PARTITION_SIGNATURE_FAILED))
            snprintf(b->msg[0], sizeof(b->msg[0]), "%s can't be opened on its own. Open the update's copy.", v->path + 1);
        else {
            char what[300];
            snprintf(what, sizeof(what), "Could not open %s", v->path + 1);
            log_rc(what, rc);
            snprintf(b->msg[0], sizeof(b->msg[0]), "Could not open %s: 0x%x (%s)", v->path + 1, rc, rc_name(rc));
        }
        ui_reset_cancel();
        free(src);
        return false;
    }
    ui_reset_cancel();

    if (b->m.is_storage) {
        bool requires_update = false;
        rc = romfs_index_load(&b->m.st, b->m.size, base && src->content_type == CT_PROGRAM, &requires_update, &b->rx);
        if (R_FAILED(rc) || requires_update) {
            if (requires_update)
                snprintf(b->msg[0], sizeof(b->msg[0]), "%s is empty here (sparse base program). Open the update's copy.",
                         v->path + 1);
            else
                snprintf(b->msg[0], sizeof(b->msg[0]), "Could not read %s: 0x%x (%s)", v->path + 1, rc, rc_name(rc));
            romfs_index_free(&b->rx);
            mount_close(&b->m);
            free(src);
            return false;
        }
        b->romfs = true;
        b->rdir = -1;
    } else {
        b->fsdir[0] = 0;
    }
    free(src);
    b->view = index;
    snprintf(b->outdir, sizeof(b->outdir), "%s%s", b->t->root, v->path);
    return true;
}

static void dump_entry(Browser* b, const Entry* e) {
    Dumper* d = b->d;
    char name[80];
    fit(name, sizeof(name), e->name, 50, false);
    busy("Dumping %s. Press B to cancel.", name);
    d->bytes = d->files = d->errors = 0;
    d->start_tick = armGetSystemTick();
    d->status_tick = 0;
    char label[48];
    snprintf(label, sizeof(label), "%.40s", b->t->views[b->view].path + 1);
    d->label = label;
    ui_reset_cancel();

    char out[FS_MAX_PATH] = "", rel[FS_MAX_PATH];
    Result rc;
    if (b->romfs) {
        rc = dump_romfs_file(d, &b->m.st, b->m.size, &b->rx, e->index, b->outdir, out, sizeof(out));
    } else if (snprintf(rel, sizeof(rel), "%s/%s", b->fsdir, e->name) >= (int)sizeof(rel) - 1) {
        rc = OC_ERR(OcErr_PathTooLong);
    } else {
        rc = dump_fs_file(d, &b->m.fs, rel, e->size, b->outdir, out, sizeof(out));
    }
    d->label = NULL;
    ui_reset_cancel();

    if (R_SUCCEEDED(rc)) {
        char size[24];
        size_text(size, sizeof(size), e->size);
        oc_log("Dumped sdmc:%s (%s)", out, size);
        snprintf(b->msg[0], sizeof(b->msg[0]), "Dumped %s (%s) to:", name, size);
        snprintf(b->msg[1], sizeof(b->msg[1]), "sdmc:%s", out);
    } else if (is_cancel(rc)) {
        oc_log("Cancelled %s", out[0] ? out : e->name);
        snprintf(b->msg[0], sizeof(b->msg[0]), "Cancelled %s.", name);
    } else {
        char what[FS_MAX_PATH + 16];
        snprintf(what, sizeof(what), "Dump sdmc:%s", out[0] ? out : e->name);
        log_rc(what, rc);
        snprintf(b->msg[0], sizeof(b->msg[0]), "Could not dump %s: 0x%x (%s)", name, rc, rc_name(rc));
    }
}

static void enter(Browser* b) {
    if (!b->n) return;
    const Entry* e = &b->e[b->cursor];
    b->msg[0][0] = b->msg[1][0] = 0;
    if (!e->dir) {
        dump_entry(b, e);
        return;
    }
    if (b->view < 0 && e->index >= 0) {
        if (!open_view(b, e->index)) return;
    } else if (b->view < 0) {
        const size_t len = strlen(b->vpath);
        snprintf(b->vpath + len, sizeof(b->vpath) - len, "/%s", e->name);
    } else if (b->romfs) {
        b->rdir = e->index;
    } else {
        const size_t len = strlen(b->fsdir);
        if (len + 1 + strlen(e->name) >= sizeof(b->fsdir)) {
            snprintf(b->msg[0], sizeof(b->msg[0]), "Path too long.");
            return;
        }
        snprintf(b->fsdir + len, sizeof(b->fsdir) - len, "/%s", e->name);
    }
    if (b->depth < 64) b->saved[b->depth] = b->cursor;
    b->depth++;
    relist(b);
}

// Returns false at the top, where B leaves the browser.
static bool leave(Browser* b) {
    if (!b->depth) return false;
    b->msg[0][0] = b->msg[1][0] = 0;
    if (b->view >= 0 && b->romfs && b->rdir >= 0) {
        b->rdir = b->rx.dirs[b->rdir].parent;
    } else if (b->view >= 0 && !b->romfs && b->fsdir[0]) {
        *strrchr(b->fsdir, '/') = 0;
    } else if (b->view >= 0) {
        close_view(b); // vpath is still the folder that holds the view
    } else {
        char* slash = strrchr(b->vpath, '/');
        if (slash) *slash = 0;
    }
    b->depth--;
    relist(b);
    if (b->depth < 64 && b->saved[b->depth] < b->n) b->cursor = b->saved[b->depth];
    return true;
}

static void wait_for_a(void) {
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & HidNpadButton_A) return;
        consoleUpdate(NULL);
    }
}

bool browse_game(const Game* game, Dumper* d) {
    printf("\x1b[2J\x1b[1;1H");
    oc_log("Reading the contents of %s [%016lX]...", game->name[0] ? game->name : "Unknown title", game->title);
    consoleUpdate(NULL);

    Browser* b = calloc(1, sizeof(Browser));
    if (!b) return false;
    b->game = game;
    b->d = d;
    b->view = -1;
    Result rc = game_tree_open(game, &b->t);
    if (R_FAILED(rc)) {
        log_rc("List installed content", rc);
        oc_log("Log: " LOG_PATH ". Press A to return to the list.");
        wait_for_a();
        free(b);
        return false;
    }
    snprintf(b->msg[0], sizeof(b->msg[0]), "Files are saved under sdmc:%s/, as in a full dump.", b->t->root);
    relist(b);
    draw(b);

    bool exit_app = false;
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        const u64 down = padGetButtonsDown(&g_pad);
        bool redraw = false;
        if (down & HidNpadButton_Plus) {
            exit_app = true;
            break;
        }
        if (down & HidNpadButton_AnyDown && b->cursor + 1 < b->n) b->cursor++, redraw = true;
        if (down & HidNpadButton_AnyUp && b->cursor > 0) b->cursor--, redraw = true;
        if (down & HidNpadButton_AnyRight && b->n)
            b->cursor = b->cursor + ROWS < b->n ? b->cursor + ROWS : b->n - 1, redraw = true;
        if (down & HidNpadButton_AnyLeft) b->cursor = b->cursor > ROWS ? b->cursor - ROWS : 0, redraw = true;
        if (down & HidNpadButton_A) enter(b), redraw = true;
        else if (down & HidNpadButton_B) {
            if (!leave(b)) break;
            redraw = true;
        }
        if (redraw) {
            if (b->cursor < b->top) b->top = b->cursor;
            if (b->cursor >= b->top + ROWS) b->top = b->cursor - ROWS + 1;
            draw(b);
        }
        consoleUpdate(NULL);
    }
    if (!appletMainLoop()) exit_app = true;

    close_view(b);
    clear_entries(b);
    free(b->e);
    game_tree_close(b->t);
    free(b);
    return exit_app;
}
