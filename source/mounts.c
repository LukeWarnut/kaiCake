// Opening game sections. Port of engine/mounts.cjs (createGameFiles),
// engine/program.cjs, engine/fs-context.cjs and engine/dlc.cjs.
//
// The PC version reached some FS objects by rewriting FS's memory through the
// ns2jb exploit. On kaiHEN those objects come from normal IPC instead:
//  - fsp-ldr (CodeFS) is opened through HEN's FS-identity SM session.
//  - fsp-pr (program registry) is opened the same way. FS accepts
//    RegisterProgram only from an initial process, so this can be refused;
//    the dumper then reports which sections need it.
//  - The composed update RomFS is opened with OpenDataStorageByProgramId on
//    the FS root after registering the program, instead of patching a
//    session's process ID in FS's memory.
//  - The program index map cannot be read back without FS memory, so it is
//    registered without restoring the previous map.
#include "mounts.h"
#include "services.h"

const char* const g_section_names[] = { "meta", "romfs", "exefs", "logo", "control", "manual", "legal" };

#define RC_ES_NEED_RIGHTS_A 0x1491
#define RC_ES_NEED_RIGHTS_B 0x691
#define RC_FS_PERMISSION_DENIED 0x320002

// ---------------------------------------------------------------- context

void game_ctx_init(GameCtx* g, u64 title, const Records* updates) {
    memset(g, 0, sizeof(*g));
    g->title = title;
    g->updates = updates;
}

void game_ctx_free(GameCtx* g) {
    for (size_t i = 0; i < g->pool_n; i++) free(g->pool[i]);
    free(g->pool);
    for (size_t i = 0; i < g->prepared_n; i++) free(g->prepared[i]);
    free(g->prepared);
    if (g->license_open) serviceClose(&g->license);
    memset(g, 0, sizeof(*g));
}

static Source* keep_source(GameCtx* g, const Source* s) {
    if (g->pool_n == g->pool_cap) {
        size_t cap = g->pool_cap ? g->pool_cap * 2 : 16;
        Source** p = realloc(g->pool, cap * sizeof(*p));
        if (!p) return NULL;
        g->pool = p;
        g->pool_cap = cap;
    }
    Source* copy = malloc(sizeof(Source));
    if (!copy) return NULL;
    *copy = *s;
    g->pool[g->pool_n++] = copy;
    return copy;
}

void mount_close(Mounted* m) {
    if (m->is_storage) fsStorageClose(&m->st);
    else fsFsClose(&m->fs);
    memset(m, 0, sizeof(*m));
}


// Deferred operations. Each one opens something into a Mounted.
typedef struct Op {
    Result (*fn)(struct Op* op, Mounted* out);
} Op;

// ---------------------------------------------------------------- CodeFS

static Result open_code_raw(u64 program_id, u8 storage, u8 attributes, FsFileSystem* out) {
    Service* ldr;
    Result rc = service_get("fsp-ldr", &ldr);
    if (R_FAILED(rc)) return rc;
    const struct { u8 attributes; u8 storage; u8 pad[6]; u64 program_id; } in = { attributes, storage, {0}, program_id };
    u8 code_info[0x1a4]; // RSA-3072 signature, hash and flags on Switch 2
    return serviceDispatchIn(ldr, 0, in,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { code_info, sizeof(code_info) } },
        .out_num_objects = 1, .out_objects = &out->s);
}

typedef struct { Op op; u64 program_id; u8 storage, attributes; } CodeRawOp;
static Result code_raw_fn(Op* o, Mounted* out) {
    CodeRawOp* c = (CodeRawOp*)o;
    out->is_storage = false;
    return open_code_raw(c->program_id, c->storage, c->attributes, &out->fs);
}

static Result read_npdm(FsFileSystem* code, u8** out, size_t* out_size) {
    FsFile f;
    Result rc = fsFsOpenFile(code, "/main.npdm", FsOpenMode_Read, &f);
    if (R_SUCCEEDED(rc)) {
        s64 size = 0;
        rc = fsFileGetSize(&f, &size);
        if (R_SUCCEEDED(rc) && (size < 0x80 || size > 0x100000)) rc = OC_ERR(OcErr_Invalid);
        u8* buf = R_SUCCEEDED(rc) ? malloc(size) : NULL;
        if (R_SUCCEEDED(rc) && !buf) rc = OC_ERR(OcErr_NoMemory);
        u64 got = 0;
        if (R_SUCCEEDED(rc)) rc = fsFileRead(&f, 0, buf, size, 0, &got);
        if (R_SUCCEEDED(rc) && got != (u64)size) rc = OC_ERR(OcErr_Invalid);
        if (R_SUCCEEDED(rc)) {
            *out = buf;
            *out_size = size;
        } else {
            free(buf);
        }
        fsFileClose(&f);
    }
    fsFsClose(code);
    return rc;
}

// FS access header (from ACI) and FS access control (from ACID) of an NPDM.
static Result access_controls(const u8* npdm, size_t size, const u8** fah, u32* fah_size, const u8** fac, u32* fac_size) {
    const u32 aci = rd32(npdm + 0x70), aci_size = rd32(npdm + 0x74);
    const u32 acid = rd32(npdm + 0x78), acid_size = rd32(npdm + 0x7c);
    if ((u64)aci + aci_size > size || (u64)acid + acid_size > size || aci_size < 0x40 || acid_size < 0x240)
        return OC_ERR(OcErr_Invalid);
    // Switch 2 signs ACID with RSA-3072 (0x300), Switch 1 with RSA-2048 (0x200).
    u32 header;
    if (!memcmp(npdm + acid + 0x200, "ACID", 4)) header = 0x200;
    else if (acid_size >= 0x340 && !memcmp(npdm + acid + 0x300, "ACID", 4)) header = 0x300;
    else return OC_ERR(OcErr_Invalid);

    const u32 h_at = rd32(npdm + aci + 0x20), h_size = rd32(npdm + aci + 0x24);
    const u32 c_at = rd32(npdm + acid + header + 0x20), c_size = rd32(npdm + acid + header + 0x24);
    if ((u64)h_at + h_size > aci_size || (u64)c_at + c_size > acid_size) return OC_ERR(OcErr_Invalid);
    *fah = npdm + aci + h_at;
    *fah_size = h_size;
    *fac = npdm + acid + c_at;
    *fac_size = c_size;
    return 0;
}

// ---------------------------------------------------------------- program registry

static Result fspr_register(Service* pr, u64 pid, u64 program_id, u8 storage,
                            const u8* fah, u32 fah_size, const u8* fac, u32 fac_size) {
    const struct { u8 storage; u8 pad[7]; u64 pid, program_id, fah_size, fac_size; } in =
        { storage, {0}, pid, program_id, fah_size, fac_size };
    return serviceDispatchIn(pr, 0, in,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { fah, fah_size }, { fac, fac_size } });
}

// The program ID this process runs as. Under title takeover it is the
// game's, and FS knows this process as that game.
static u64 self_program_id(void) {
    static u64 id;
    static bool known;
    if (!known && R_SUCCEEDED(svcGetInfo(&id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0))) known = true;
    return known ? id : 0;
}

// Registers a temporary program context so that FS can find the program by
// ID, then opens its composed RomFS (or manual) through the FS root.
// Under title takeover, FS should compose the RomFS for this process the same
// way it does for the game, with neither fsp-pr nor the FS root. On kaiHEN
// protocol 7 FS answers 0x1408 (lr DebugProgramNotFound) instead, even with
// lr's program paths set on every storage, so this is kept only in case a
// later kaiHEN makes it work.
static Result open_program_content(GameCtx* g, u64 program_id, u8 storage, const u8* npdm, size_t npdm_size,
                                   bool manual, Mounted* out) {
    const u8 *fah, *fac;
    u32 fah_size, fac_size;
    Result rc = access_controls(npdm, npdm_size, &fah, &fah_size, &fac, &fac_size);
    if (R_FAILED(rc)) {
        oc_log("Could not read the program's access control");
        return rc;
    }

    if (!manual && g->takeover && self_program_id() == program_id) {
        out->is_storage = true;
        rc = fsOpenDataStorageByCurrentProcess(&out->st);
        if (R_SUCCEEDED(rc)) {
            oc_log("Opened the update RomFS through this process (title takeover)");
            return 0;
        }
        log_rc("Open the update RomFS through this process (title takeover)", rc);
        memset(out, 0, sizeof(*out));
    }

    Service* pr = NULL;
    Result reg = g->program_registry_denied ? OC_ERR(OcErr_NoHen) : service_get("fsp-pr", &pr);
    // Random ID for the "process" that owns the temporary context.
    const u64 owner = 0xf000000000000000ULL | (randomGet64() & 0x00ffffffffffffffULL);
    bool registered = false;
    if (R_SUCCEEDED(reg)) {
        reg = fspr_register(pr, owner, program_id, storage, fah, fah_size, fac, fac_size);
        if (rc_is(reg, RC_FS_PERMISSION_DENIED)) {
            // Tell FS who we are, then try once more.
            const u64 placeholder = 0;
            serviceDispatchIn(pr, 65000, placeholder, .in_send_pid = true);
            reg = fspr_register(pr, owner, program_id, storage, fah, fah_size, fac, fac_size);
        }
        if (R_SUCCEEDED(reg)) registered = true;
    }
    if (!registered && !g->program_registry_denied) {
        log_rc("Register temporary program context (fsp-pr)", reg);
        if (rc_is(reg, 0x615))
            oc_log("fsp-pr is not a registered service on this firmware (the PC version reached it through"
                   " FS memory, which homebrew can't do).");
        oc_log("Without it, FS only composes an update with its base (update RomFS, update manuals) while"
               " the system has that game's program registered, i.e. while the game is running.");
        g->program_registry_denied = true;
    }

    if (manual) {
        out->is_storage = false;
        rc = root_open_filesystem_with_patch(program_id, 4, &out->fs);
    } else {
        out->is_storage = true;
        rc = root_open_data_storage_by_program_id(program_id, &out->st);
    }

    if (registered) {
        Result un = serviceDispatchIn(pr, 1, owner);
        if (R_FAILED(un)) log_rc("Remove temporary program context", un);
    }
    if (R_FAILED(rc))
        log_rc(manual ? "OpenFileSystemWithPatch" : "OpenDataStorageByProgramId", rc);
    return rc;
}

typedef struct { Op op; GameCtx* g; u64 program_id; u8 storage; const u8* npdm; size_t npdm_size; bool manual; } ProgramContentOp;
static Result program_content_fn(Op* o, Mounted* out) {
    ProgramContentOp* c = (ProgramContentOp*)o;
    return open_program_content(c->g, c->program_id, c->storage, c->npdm, c->npdm_size, c->manual, out);
}

// ---------------------------------------------------------------- licenses

static Result linked_accounts(u8 (*out)[8], u32* count) {
    *count = 0;
    Service* acc;
    Result rc = service_get("acc:su", &acc);
    if (R_FAILED(rc)) return rc;
    AccountUid users[8];
    memset(users, 0, sizeof(users));
    rc = serviceDispatch(acc, 2,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_Out },
        .buffers = { { users, sizeof(users) } });
    if (R_FAILED(rc)) return rc;
    for (int i = 0; i < 8; i++) {
        if (!users[i].uid[0] && !users[i].uid[1]) continue;
        Service manager;
        if (R_FAILED(serviceDispatchIn(acc, 102, users[i], .out_num_objects = 1, .out_objects = &manager))) continue;
        u8 id[8] = {0};
        Result r = serviceDispatchOut(&manager, 120, id);
        serviceClose(&manager);
        if (R_FAILED(r) || !rd64(id)) continue;
        bool dup = false;
        for (u32 j = 0; j < *count; j++) dup |= !memcmp(out[j], id, 8);
        if (!dup) memcpy(out[(*count)++], id, 8);
    }
    return 0;
}

// Asks es to load the title key for a content. Nothing is decrypted here;
// FS uses the key when it reads the content for us.
static Result prepare_license(GameCtx* g, const Source* src, bool* prepared) {
    *prepared = false;
    u64 check;
    Result rc = root_get_program_id(src->path, src->attributes, &check);
    if (R_FAILED(rc)) return rc;

    Service* ncm;
    Service store;
    if (R_FAILED(rc = service_get("ncm", &ncm))) return rc;
    if (R_FAILED(rc = serviceDispatchIn(ncm, 4, src->storage, .out_num_objects = 1, .out_objects = &store))) return rc;
    struct __attribute__((packed)) { u8 id[16]; u8 attributes; } in;
    memcpy(in.id, src->content_id, 16);
    in.attributes = src->attributes;
    struct { u8 rights[16]; u8 key_generation; u8 pad[7]; } rights = {0};
    rc = serviceDispatchInOut(&store, 20, in, rights);
    serviceClose(&store);
    if (R_FAILED(rc)) return rc;

    static const u8 zero[16];
    if (!memcmp(rights.rights, zero, 16)) return 0;

    u8 rights_app[8]; // es looks the title up by the first 8 bytes, as an ID
    for (int i = 0; i < 8; i++) rights_app[i] = rights.rights[7 - i];
    if (rd64(rights.rights + 8) & (1ULL << 52)) return OC_ERR(OcErr_OriginalRequired);

    Service* es;
    if (R_FAILED(rc = service_get("es", &es))) return rc;
    const u32 key_generation = rights.key_generation;
#define ES_PREPARE() serviceDispatch(es, 503, \
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, \
        .buffers = { { rights.rights, 16 }, { &key_generation, 4 } })
    Result result = ES_PREPARE();

    const u32 c = rc_canonical(result);
    if (R_FAILED(result) && (c == RC_ES_NEED_RIGHTS_A || c == RC_ES_NEED_RIGHTS_B)) {
        if (!g->license_open) {
            if (R_FAILED(rc = serviceDispatch(es, 2001, .out_num_objects = 1, .out_objects = &g->license))) {
                log_rc("Create export rights context", rc);
                return rc;
            }
            g->license_open = true;
        }
        const u64 app = rd64(rights_app);
        bool known = false;
        for (u32 i = 0; i < g->license_app_count; i++) known |= g->license_apps[i] == app;
        if (!known) {
            if (R_FAILED(rc = serviceDispatch(&g->license, 2,
                    .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                    .buffers = { { rights_app, 8 } }))) {
                log_rc("Select export title rights", rc);
                return rc;
            }
            if (g->license_app_count < 64) g->license_apps[g->license_app_count++] = app;
        }
        // Ask for title rights on all accounts.
#define SELECT_ACCOUNTS() ({ const u8 all = 1; serviceDispatchIn(&g->license, 17, all, \
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In }, \
        .buffers = { { rights_app, 8 }, { g->first_account, 8 } }); })
        if (R_FAILED(rc = SELECT_ACCOUNTS())) {
            log_rc("Request export title account rights", rc);
            return rc;
        }
        if (R_FAILED(rc = serviceDispatch(&g->license, 3))) {
            log_rc("Evaluate export title rights", rc);
            return rc;
        }
        result = ES_PREPARE();

        const u32 c2 = rc_canonical(result);
        if (R_FAILED(result) && (c2 == RC_ES_NEED_RIGHTS_A || c2 == RC_ES_NEED_RIGHTS_B) && !g->account_selected) {
            // Still nothing: use each linked account's rights instead.
            u8 accounts[8][8];
            u32 n = 0;
            if (R_FAILED(rc = linked_accounts(accounts, &n))) {
                log_rc("List linked accounts", rc);
                return rc;
            }
            const u8 single = 0;
            if (R_FAILED(rc = serviceDispatchIn(&g->license, 1, single,
                    .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                    .buffers = { { accounts, n * 8 } }))) {
                log_rc("Select export account rights", rc);
                return rc;
            }
            g->account_selected = true;
            if (n) memcpy(g->first_account, accounts[0], 8);
            if (R_FAILED(rc = SELECT_ACCOUNTS())) {
                log_rc("Request export title account rights", rc);
                return rc;
            }
            if (R_FAILED(rc = serviceDispatch(&g->license, 3))) {
                log_rc("Evaluate selected export account rights", rc);
                return rc;
            }
            result = ES_PREPARE();
        }
#undef SELECT_ACCOUNTS
    }
#undef ES_PREPARE
    if (R_FAILED(result)) {
        log_rc("es prepare installed title license", result);
        return result;
    }
    // Activate the prepared keys (needed for NSO titles).
    if (g->license_open && R_FAILED(rc = serviceDispatch(&g->license, 102))) {
        log_rc("Activate prepared title keys", rc);
        return rc;
    }
    *prepared = true;
    return 0;
}

// Runs op; when FS reports a missing title key, prepares the license of the
// content or its original and tries again.
static Result with_update_licenses(GameCtx* g, const Source* src, const Source* orig, Op* op, Mounted* out) {
    bool tried_src = false, tried_orig = false;
    for (;;) {
        Result rc = op->fn(op, out);
        if (!rc_is(rc, RC_NCA_EXTERNAL_KEY_NOT_FOUND)) return rc;

        bool prepared = false;
        const Source* candidates[2] = { src, orig };
        bool* tried[2] = { &tried_src, &tried_orig };
        for (int i = 0; i < 2 && !prepared; i++) {
            if (!candidates[i] || *tried[i]) continue;
            *tried[i] = true;
            bool got = false;
            Result lr = prepare_license(g, candidates[i], &got);
            if (i == 0 && R_MODULE(lr) == OC_MODULE && R_DESCRIPTION(lr) == OcErr_OriginalRequired) continue;
            if (R_FAILED(lr)) return lr;
            prepared = got;
        }
        if (!prepared) return rc;
    }
}

// ---------------------------------------------------------------- lr locations

typedef struct {
    bool valid;
    char path[0x301];
    u8 attributes[16];
} Location;

static void location_of(const Source* s, Location* out) {
    memset(out, 0, sizeof(*out));
    out->valid = true;
    snprintf(out->path, sizeof(out->path), "%s", s->path);
    out->attributes[0] = s->attributes;
}

static bool location_same(const Location* a, const Location* b) {
    return a->valid && b->valid && !strcmp(a->path, b->path) && !memcmp(a->attributes, b->attributes, 16);
}

// lr takes paths as a 0x300-byte buffer.
static void copy_path(char out[0x300], const char* in) {
    size_t n = strlen(in);
    if (n > 0x2ff) n = 0x2ff;
    memset(out, 0, 0x300);
    memcpy(out, in, n);
}

static Result read_location(Service* resolver, u64 program_id, u32 cmd, Location* out) {
    memset(out, 0, sizeof(*out));
    Result rc = serviceDispatchInOut(resolver, cmd, program_id, out->attributes,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_Out | SfBufferAttr_FixedSize },
        .buffers = { { out->path, 0x300 } });
    if (R_FAILED(rc)) {
        const u32 c = rc_canonical(rc);
        const bool absent = (cmd == 0 || cmd == 16) ? (c == 0x408 || c == 0x1408) : c == 0xc08;
        memset(out, 0, sizeof(*out));
        return absent ? 0 : rc;
    }
    out->path[0x300] = 0;
    out->valid = true;
    return 0;
}

static Result write_location(Service* resolver, u64 program_id, u64 owner, const Location* loc, u32 cmd) {
    struct { u64 program_id, owner; u8 attributes[16]; } in = { program_id, owner, {0} };
    memcpy(in.attributes, loc->attributes, 16);
    char path[0x300];
    copy_path(path, loc->path);
    return serviceDispatchIn(resolver, cmd, in,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In | SfBufferAttr_FixedSize },
        .buffers = { { path, sizeof(path) } });
}

static Result lr_open(u32 cmd, const u8* storage, Service* out) {
    Service* lr;
    Result rc = service_get("lr", &lr);
    if (R_FAILED(rc)) return rc;
    if (storage) return serviceDispatchIn(lr, cmd, *storage, .out_num_objects = 1, .out_objects = out);
    return serviceDispatch(lr, cmd, .out_num_objects = 1, .out_objects = out);
}

// ---------------------------------------------------------------- program index map

typedef struct {
    u64 runtime;
    u8 original_storage;
    u8 patch_attributes;
    Source* orig;
} PatchSelection;

typedef struct SelOp {
    Result (*fn)(struct SelOp* op, const PatchSelection* sel, Mounted* out);
} SelOp;

static Result with_program_index_map(GameCtx* g, u64 title, u64 runtime, u8 index, SelOp* op,
                                     const PatchSelection* sel, Mounted* out) {
    struct { u64 program_id, application_id; u8 index, flags; u8 pad[14]; } entry = { runtime, title, index, 0, {0} };
    Result rc = root_register_program_index_map(&entry, 1);
    if (R_FAILED(rc)) {
        log_rc("Register program index mapping", rc);
        return rc;
    }
    if (!g->warned_index_map) {
        oc_log("Note: FS's program index map was replaced for %016lX (it is set again when a game starts).", title);
        g->warned_index_map = true;
    }
    return op->fn(op, sel, out);
}

// Whether this process is the game's program under title takeover, and
// was started with the update being opened.
static bool is_takeover_of(GameCtx* g, const Source* src) {
    const u64 self = self_program_id();
    if (!g->self_logged) {
        g->self_logged = true;
        oc_log("kaiCake is running as program %016lX%s", self,
               self == src->runtime_program_id ? " (title takeover of this game)" : "");
    }
    if (self != src->runtime_program_id) return false;
    for (size_t i = 0; i < g->updates->n; i++)
        if (g->updates->v[i].version != src->version) {
            oc_log("More than one update version is installed; not using this process for v%u.", src->version);
            return false;
        }
    return true;
}

// Points lr at the content we want (as if the game were launching with it),
// runs op, then puts every location back.
static Result select_patch(GameCtx* g, u64 title, Source* src, Source* orig, SelOp* op, Mounted* out) {
    const bool indexed = src->selection == SEL_UPDATE && src->program_index != 0;
    if (!src->has_runtime_program_id) return OC_ERR(OcErr_Invalid);
    if (indexed && (!orig || orig->program_index != src->program_index)) {
        oc_log("No matching base program found for update index %u", src->program_index);
        return OC_ERR(OcErr_NotFound);
    }
    Source found;
    if (!orig) {
        Result rc = find_original_content(title, &found);
        if (R_FAILED(rc)) return rc;
        orig = keep_source(g, &found);
        if (!orig) return OC_ERR(OcErr_NoMemory);
    }

    Service resolvers[2];
    u8 resolver_storage[2];
    int nres = 0;
    Service registered;
    bool registered_open = false, attempted = false;
    Location previous = {0}, original, patch;
    struct { u32 read, write, erase; bool changed; Location prev; } paths[2] = {
        { 0, 10, 12, false, {0} }, { 16, 18, 19, false, {0} } };
    int npaths = 0;
    Result rc = 0;

    location_of(orig, &original);
    location_of(src, &patch);
    const u8 original_storage = orig->storage;

    if (src->selection == SEL_UPDATE) {
        const u8 storages[2] = { orig->storage, src->storage };
        for (int i = 0; i < (indexed ? 1 : 2) && R_SUCCEEDED(rc); i++) {
            bool have = false;
            for (int j = 0; j < nres; j++) have |= resolver_storage[j] == storages[i];
            if (have) continue;
            rc = lr_open(0, &storages[i], &resolvers[nres]);
            if (R_SUCCEEDED(rc)) resolver_storage[nres++] = storages[i];
        }
        if (R_SUCCEEDED(rc) && !indexed) {
            Service* ro = NULL;
            Service* rp = NULL;
            for (int j = 0; j < nres; j++) {
                if (resolver_storage[j] == orig->storage) ro = &resolvers[j];
                if (resolver_storage[j] == src->storage) rp = &resolvers[j];
            }
            rc = read_location(ro, title, 0, &original);
            if (R_SUCCEEDED(rc)) rc = read_location(rp, src->content_title, 0, &patch);
            if (R_SUCCEEDED(rc) && !patch.valid) {
                oc_log("lr has no program location for update %016lX", src->content_title);
                rc = OC_ERR(OcErr_NotFound);
            }
        }
    }
    if (R_FAILED(rc)) goto cleanup;

    if (R_FAILED(rc = lr_open(1, NULL, &registered))) goto cleanup;
    registered_open = true;
    if (R_FAILED(rc = read_location(&registered, src->runtime_program_id, 0, &previous))) goto cleanup;
    attempted = true;
    if (R_FAILED(rc = write_location(&registered, src->runtime_program_id, title, &patch, 1))) {
        log_rc("Register patch location", rc);
        goto cleanup;
    }

    if (indexed) {
        Location selected;
        location_of(orig, &selected);
        for (int i = 0; i < 2 && R_SUCCEEDED(rc); i++, npaths++)
            rc = read_location(&resolvers[0], orig->runtime_program_id, paths[i].read, &paths[i].prev);
        for (int i = 0; i < npaths && R_SUCCEEDED(rc); i++) {
            if (location_same(&paths[i].prev, &selected)) continue;
            paths[i].changed = true;
            rc = write_location(&resolvers[0], orig->runtime_program_id, title, &selected, paths[i].write);
        }
        if (R_FAILED(rc)) {
            log_rc("Select original program location", rc);
            goto cleanup;
        }
    }

    g->takeover = src->selection == SEL_UPDATE && is_takeover_of(g, src);

    {
        const PatchSelection sel = { src->runtime_program_id, original_storage, patch.attributes[0], orig };
        rc = src->runtime_program_id == title
            ? op->fn(op, &sel, out)
            : with_program_index_map(g, title, src->runtime_program_id, src->program_index, op, &sel, out);
    }

cleanup:
    g->takeover = false;
    // Undo our redirections: restore normal before debug.
    for (int i = 0; i < npaths; i++) {
        if (!paths[i].changed) continue;
        const u64 pid = orig->runtime_program_id;
        Result r = serviceDispatchIn(&resolvers[0], paths[i].erase, pid);
        if (R_SUCCEEDED(r) && paths[i].prev.valid) {
            Location now;
            r = read_location(&resolvers[0], pid, paths[i].read, &now);
            if (R_SUCCEEDED(r) && !location_same(&now, &paths[i].prev))
                r = write_location(&resolvers[0], pid, title, &paths[i].prev, paths[i].write);
        }
        if (R_FAILED(r)) log_rc("Restore original program location", r);
    }
    if (attempted) {
        Result r;
        if (previous.valid) {
            r = write_location(&registered, src->runtime_program_id, title, &previous, 1);
        } else {
            Location now;
            r = read_location(&registered, src->runtime_program_id, 0, &now);
            if (R_SUCCEEDED(r) && now.valid) r = serviceDispatchIn(&registered, 2, src->runtime_program_id);
        }
        if (R_FAILED(r)) log_rc("Restore registered program location", r);
    }
    if (registered_open) serviceClose(&registered);
    for (int i = nres; i-- > 0;) serviceClose(&resolvers[i]);
    return rc;
}

// ---------------------------------------------------------------- code / update / manual / DLC

typedef struct { SelOp op; GameCtx* g; Source* src; } CodeSelOp;
static Result code_sel_fn(SelOp* o, const PatchSelection* sel, Mounted* out) {
    (void)sel;
    CodeSelOp* c = (CodeSelOp*)o;
    CodeRawOp raw = { { code_raw_fn }, c->src->runtime_program_id, c->src->storage, c->src->attributes };
    return with_update_licenses(c->g, c->src, NULL, &raw.op, out);
}

static Result open_code(GameCtx* g, Source* src, Mounted* out) {
    out->is_storage = false;
    if (src->program_index || src->selection == SEL_DLC) {
        CodeSelOp op = { { code_sel_fn }, g, src };
        return select_patch(g, src->application_title, src, src, &op.op, out);
    }
    return open_code_raw(src->runtime_program_id, src->storage, src->attributes, &out->fs);
}

typedef struct { Op op; GameCtx* g; const PatchSelection* sel; Section section; } UpdateInnerOp;
static Result update_inner_fn(Op* o, Mounted* out) {
    UpdateInnerOp* c = (UpdateInnerOp*)o;
    const PatchSelection* s = c->sel;
    FsFileSystem code;
    Result rc = open_code_raw(s->runtime, s->original_storage, s->patch_attributes, &code);
    if (R_FAILED(rc)) return rc;
    if (c->section == SEC_EXEFS) {
        out->is_storage = false;
        out->fs = code;
        return 0;
    }
    u8* npdm;
    size_t npdm_size;
    if (R_FAILED(rc = read_npdm(&code, &npdm, &npdm_size))) return rc;
    rc = open_program_content(c->g, s->runtime, s->original_storage, npdm, npdm_size, false, out);
    free(npdm);
    return rc;
}

typedef struct { SelOp op; GameCtx* g; Source* src; Section section; } UpdateSelOp;
static Result update_sel_fn(SelOp* o, const PatchSelection* sel, Mounted* out) {
    UpdateSelOp* c = (UpdateSelOp*)o;
    UpdateInnerOp inner = { { update_inner_fn }, c->g, sel, c->section };
    return with_update_licenses(c->g, c->src, sel->orig, &inner.op, out);
}

// An update's program, composed by FS on top of its base program.
static Result open_update(GameCtx* g, Source* src, Source* orig, Section section, Mounted* out) {
    UpdateSelOp op = { { update_sel_fn }, g, src, section };
    return select_patch(g, g->title, src, orig, &op.op, out);
}

typedef struct { Op op; GameCtx* g; Source* src; } OpenCodeOp;
static Result open_code_fn(Op* o, Mounted* out) {
    OpenCodeOp* c = (OpenCodeOp*)o;
    return open_code(c->g, c->src, out);
}

// Points lr's manual locations at the original manual and the update's
// manual, runs op, then restores them.
static Result with_manual_paths(GameCtx* g, u64 title, const Source* src, const Source* orig, u64 program_id,
                                Op* op, Mounted* out) {
    (void)g;
    struct {
        u32 open_cmd; bool by_storage; u32 read, write, erase; const Source* source;
        Service handle; bool open, changed; Location previous;
    } specs[2] = {
        { 0, true, 3, 6, 14, orig, {0}, false, false, {0} },
        { 1, false, 4, 5, 6, src, {0}, false, false, {0} },
    };
    Result rc = 0;
    for (int i = 0; i < 2 && R_SUCCEEDED(rc); i++) {
        rc = lr_open(specs[i].open_cmd, specs[i].by_storage ? &orig->storage : NULL, &specs[i].handle);
        if (R_FAILED(rc)) break;
        specs[i].open = true;
        if (R_FAILED(rc = read_location(&specs[i].handle, program_id, specs[i].read, &specs[i].previous))) break;
        Location selected;
        location_of(specs[i].source, &selected);
        if (location_same(&specs[i].previous, &selected)) continue;
        specs[i].changed = true;
        rc = write_location(&specs[i].handle, program_id, title, &selected, specs[i].write);
    }
    if (R_SUCCEEDED(rc)) rc = op->fn(op, out);
    else log_rc("Select game manual location", rc);

    for (int i = 2; i-- > 0;) {
        if (!specs[i].open) continue;
        if (specs[i].changed) {
            Result r = serviceDispatchIn(&specs[i].handle, specs[i].erase, program_id);
            if (R_SUCCEEDED(r) && specs[i].previous.valid) {
                Location now;
                r = read_location(&specs[i].handle, program_id, specs[i].read, &now);
                if (R_SUCCEEDED(r) && !location_same(&now, &specs[i].previous))
                    r = write_location(&specs[i].handle, program_id, title, &specs[i].previous, specs[i].write);
            }
            if (R_FAILED(r)) log_rc("Restore game manual location", r);
        }
        serviceClose(&specs[i].handle);
    }
    return rc;
}

typedef struct { Op op; GameCtx* g; u64 title; const Source* src; const Source* orig; u64 program_id; Op* inner; } ManualPathsOp;
static Result manual_paths_fn(Op* o, Mounted* out) {
    ManualPathsOp* c = (ManualPathsOp*)o;
    return with_manual_paths(c->g, c->title, c->src, c->orig, c->program_id, c->inner, out);
}

// An update's manual, composed by FS with the original manual. FS needs the
// program's access control for this, so the program's CodeFS is read first.
static Result open_manual_patch(GameCtx* g, Source* src, Source* orig, Source* program, Source* orig_program, Mounted* out) {
    Mounted code = {0};
    Result rc;
    if (program->selection == SEL_UPDATE) {
        rc = open_update(g, program, orig_program, SEC_EXEFS, &code);
    } else {
        OpenCodeOp op = { { open_code_fn }, g, program };
        rc = with_update_licenses(g, program, NULL, &op.op, &code);
    }
    if (R_FAILED(rc)) return rc;
    u8* npdm;
    size_t npdm_size;
    if (R_FAILED(rc = read_npdm(&code.fs, &npdm, &npdm_size))) return rc;

    // Manuals use all-ones for an unspecified program.
    const u64 program_id = src->runtime_program_id == orig->runtime_program_id ? src->runtime_program_id : ~0ULL;
    ProgramContentOp content = { { program_content_fn }, g, program_id, orig->storage, npdm, npdm_size, true };
    ManualPathsOp paths = { { manual_paths_fn }, g, g->title, src, orig, program_id, &content.op };
    rc = with_update_licenses(g, src, orig, &paths.op, out);
    free(npdm);
    return rc;
}

typedef struct { Op op; u64 data_id; } DlcStorageOp;
static Result dlc_storage_fn(Op* o, Mounted* out) {
    DlcStorageOp* c = (DlcStorageOp*)o;
    out->is_storage = true;
    return root_open_data_storage_by_data_id(c->data_id, NcmStorageId_None, &out->st);
}

// A DLC update composed with its DLC: register both paths with lr's
// add-on content resolver under a temporary owner, open by data ID, undo.
static Result open_dlc_patch(GameCtx* g, Source* src, Source* orig, Mounted* out) {
    if (src->data_title != orig->content_title ||
        (orig->data_patch_title && orig->data_patch_title != src->content_title)) {
        oc_log("DLC update does not match its original DLC");
        return OC_ERR(OcErr_Mismatch);
    }
    const u64 data_id = orig->has_runtime_program_id ? orig->runtime_program_id : orig->content_title;
    const u64 owner = 0xf000000000000000ULL | (randomGet64() & 0x00ffffffffffffffULL);
    Service resolver;
    Result rc = lr_open(3, NULL, &resolver);
    if (R_FAILED(rc)) return rc;

    static char previous_paths[2][0x300];
    u8 previous_attributes[32];
    bool have_previous = false, registered = false;
    memset(previous_paths, 0, sizeof(previous_paths));
    rc = serviceDispatchInOut(&resolver, 5, data_id, previous_attributes,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { previous_paths[0], 0x300 }, { previous_paths[1], 0x300 } });
    if (R_SUCCEEDED(rc)) have_previous = true;
    else if (rc_canonical(rc) == 0xe08) rc = 0;
    else log_rc("Read existing DLC paths", rc);

    if (R_SUCCEEDED(rc)) {
        // The resolver takes the patch before the base DLC.
        static char paths[2][0x300];
        memset(paths, 0, sizeof(paths));
        copy_path(paths[0], src->path);
        copy_path(paths[1], orig->path);
        struct { u64 data_id, owner; u8 patch_attributes[16]; u8 attributes[16]; } in = { data_id, owner, {0}, {0} };
        in.patch_attributes[0] = src->attributes;
        in.attributes[0] = orig->attributes;
        registered = true;
        rc = serviceDispatchIn(&resolver, 7, in,
            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
            .buffers = { { paths[0], 0x300 }, { paths[1], 0x300 } });
        if (R_FAILED(rc)) log_rc("Register DLC and patch paths", rc);
    }
    if (R_SUCCEEDED(rc)) {
        DlcStorageOp op = { { dlc_storage_fn }, data_id };
        rc = with_update_licenses(g, src, orig, &op.op, out);
    }

    if (registered) {
        Result r = serviceDispatchIn(&resolver, 4, owner);
        if (R_FAILED(r)) log_rc("Remove temporary DLC paths", r);
        if (have_previous) {
            struct { u64 data_id, owner; u8 attributes[32]; } in = { data_id, g->title, {0} };
            memcpy(in.attributes, previous_attributes, 32);
            r = serviceDispatchIn(&resolver, 7, in,
                .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                .buffers = { { previous_paths[0], 0x300 }, { previous_paths[1], 0x300 } });
            if (R_FAILED(r)) log_rc("Restore existing DLC paths", r);
        }
    }
    serviceClose(&resolver);
    return rc;
}

// ---------------------------------------------------------------- open a section

static const ContentRef* find_content(const Record* rec, u8 type, u8 index) {
    for (u32 i = 0; rec && i < rec->content_count; i++)
        if (rec->contents[i].type == type && rec->contents[i].program_index == index) return &rec->contents[i];
    return NULL;
}

static Result open_section(GameCtx* g, const Candidate* c, Section section, Mounted* out, Source* src) {
    memset(out, 0, sizeof(*out));
    Result rc = resolve_content(g->title, c->storage, c->kind, c->rec, &c->content, 0, src);
    if (R_FAILED(rc)) {
        src->path[0] = 0;
        return rc;
    }
    const u8 idx = src->program_index;
    if (c->kind == SEL_BASE && src->content_type == CT_PROGRAM && !g->originals[idx])
        g->originals[idx] = keep_source(g, src);

    int fs_type = -1;
    switch (section) {
        case SEC_META: fs_type = 5; break;
        case SEC_LOGO: fs_type = 2; break;
        case SEC_CONTROL: fs_type = 3; break;
        case SEC_MANUAL:
        case SEC_LEGAL: fs_type = 4; break;
        default: break;
    }
    const u64 program_id = src->has_runtime_program_id ? src->runtime_program_id : src->content_title;

    if (c->kind == SEL_UPDATE && section == SEC_MANUAL && g->original_manuals[idx]) {
        src->original = g->original_manuals[idx];
        Source* orig_program = g->originals[idx] ? g->originals[idx] : g->originals[0];
        const ContentRef* pc = find_content(c->rec, CT_PROGRAM, idx);
        Source program;
        Source* prog = orig_program;
        if (pc) {
            if (R_FAILED(rc = resolve_content(g->title, c->storage, SEL_UPDATE, c->rec, pc, 0, &program))) return rc;
            prog = keep_source(g, &program);
            if (!prog) return OC_ERR(OcErr_NoMemory);
        }
        if (!prog) {
            oc_log("No game program found for manual index %u", idx);
            return OC_ERR(OcErr_NotFound);
        }
        rc = open_manual_patch(g, src, src->original, prog, orig_program, out);
        out->composed = true;
    } else if (fs_type >= 0) {
        out->is_storage = false;
        rc = root_open_filesystem(src->path, src->attributes, (u32)fs_type, program_id, &out->fs);
    } else if (c->kind == SEL_DATAPATCH) {
        const ContentRef* oc = find_content(c->original, src->content_type, idx);
        if (!oc) {
            oc_log("No original DLC content found for index %u", idx);
            return OC_ERR(OcErr_NotFound);
        }
        Source original;
        if (R_FAILED(rc = resolve_content(g->title, c->original->storage, SEL_DLC, c->original, oc, 0, &original))) return rc;
        if (!(src->original = keep_source(g, &original))) return OC_ERR(OcErr_NoMemory);
        rc = src->content_type == CT_PROGRAM ? open_update(g, src, src->original, section, out)
                                             : open_dlc_patch(g, src, src->original, out);
        out->composed = true;
    } else if (c->kind == SEL_UPDATE && src->content_type == CT_PROGRAM && idx != 0 && !g->originals[idx]) {
        // A program that only the update has, with no base program at its
        // index to patch. Switch 2 Edition game cards ship the Switch 2 build
        // this way: the card's application has the Switch 1 program (index 0)
        // and the update carries the full Switch 2 program (index 1). Open it
        // like a base program.
        Source* standalone = keep_source(g, src);
        if (!standalone) return OC_ERR(OcErr_NoMemory);
        standalone->selection = SEL_BASE;
        if (section == SEC_EXEFS) {
            rc = open_code(g, standalone, out);
        } else {
            out->is_storage = true;
            rc = root_open_storage_by_path(src->path, src->attributes, 1, &out->st);
        }
    } else if (c->kind == SEL_UPDATE && src->content_type == CT_PROGRAM) {
        src->original = g->originals[idx];
        rc = open_update(g, src, src->original, section, out);
        out->composed = true;
    } else if (section == SEC_EXEFS) {
        rc = open_code(g, src, out);
    } else {
        // Base program RomFS uses proxy type 1, data contents use 6.
        out->is_storage = true;
        rc = root_open_storage_by_path(src->path, src->attributes, src->content_type == CT_DATA ? 6 : 1, &out->st);
    }
    if (R_FAILED(rc)) return rc;

    if (out->is_storage && R_FAILED(rc = fsStorageGetSize(&out->st, &out->size))) {
        mount_close(out);
        return rc;
    }
    if (c->kind == SEL_BASE && src->content_type == CT_HTML && !g->original_manuals[idx])
        g->original_manuals[idx] = keep_source(g, src);
    return 0;
}

Result mount_open(GameCtx* g, const Candidate* c, Section section, Mounted* out, Source* src) {
    Result rc = open_section(g, c, section, out, src);
    if (!rc_is(rc, RC_NCA_EXTERNAL_KEY_NOT_FOUND) || !src->path[0]) return rc;
    for (size_t i = 0; i < g->prepared_n; i++)
        if (!strcmp(g->prepared[i], src->path)) return rc;

    char** p = realloc(g->prepared, (g->prepared_n + 1) * sizeof(char*));
    if (!p) return rc;
    g->prepared = p;
    if (!(g->prepared[g->prepared_n] = strdup(src->path))) return rc;
    g->prepared_n++;

    bool prepared;
    Result lic = prepare_license(g, src, &prepared);
    if (R_FAILED(lic)) return lic;
    return open_section(g, c, section, out, src);
}
