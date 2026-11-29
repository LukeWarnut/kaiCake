#include "services.h"
#include <kaihen.h>

typedef struct {
    char name[12];
    Service srv;
} CachedService;

static Service g_hen;
static bool g_hen_open;
static Handle g_hen_sm = INVALID_HANDLE;
static Service g_root;
static bool g_root_open;
static CachedService g_cache[16];
static u32 g_cache_count;

Service* fs_root(void) { return &g_root; }

Result services_init(void) {
    Service ro;
    Result rc = kaihenGetRoSession(&ro);
    if (R_FAILED(rc)) {
        oc_log("This NRO was not started from hbloader with kaiHEN (no ldr:ro override).");
        return OC_ERR(OcErr_NoHen);
    }
    rc = kaihenOpenHomebrewSession(&ro, &g_hen);
    if (R_FAILED(rc)) {
        log_rc("Open HEN homebrew session", rc);
        return rc;
    }
    g_hen_open = true;

    HenStatus status = {0};
    rc = henGetStatus(&g_hen, &status);
    if (R_SUCCEEDED(rc))
        oc_log("kaiHEN protocol %u (built against %u), startup result 0x%x",
             status.protocol_version, HEN_PROTOCOL_VERSION, status.initialization_result);
    else
        log_rc("HEN GetStatus", rc);

    rc = henGetServiceManager(&g_hen, &g_hen_sm);
    if (R_FAILED(rc)) {
        log_rc("HEN GetServiceManager (will use the program's own SM)", rc);
        g_hen_sm = INVALID_HANDLE;
    }

    Handle root = INVALID_HANDLE;
    rc = henGetFilesystemRoot(&g_hen, &root);
    if (R_FAILED(rc)) {
        log_rc("HEN GetFilesystemRoot", rc);
        return rc;
    }
    serviceCreate(&g_root, root);
    g_root_open = true;
    rc = serviceConvertToDomain(&g_root);
    if (R_FAILED(rc)) log_rc("Convert FS root to a domain (continuing without)", rc);
    return 0;
}

void services_exit(void) {
    for (u32 i = g_cache_count; i-- > 0;) serviceClose(&g_cache[i].srv);
    g_cache_count = 0;
    if (g_root_open) serviceClose(&g_root);
    g_root_open = false;
    // HEN's SM proxy must not get an SM Close command; only drop our handle.
    if (g_hen_sm != INVALID_HANDLE) svcCloseHandle(g_hen_sm);
    g_hen_sm = INVALID_HANDLE;
    if (g_hen_open) serviceClose(&g_hen);
    g_hen_open = false;
}

static Result hen_sm_get(const char* name, Handle* out) {
    if (g_hen_sm == INVALID_HANDLE) return OC_ERR(OcErr_NoHen);
    TipcService sm = { g_hen_sm };
    SmServiceName n = smEncodeName(name);
    return tipcDispatchIn(&sm, 1, n,
        .out_handle_attrs = { SfOutHandleAttr_HipcMove },
        .out_handles = out);
}

Result service_open_fresh(const char* name, Service* out) {
    Handle h = INVALID_HANDLE;
    Result rc = hen_sm_get(name, &h);
    if (R_SUCCEEDED(rc)) {
        serviceCreate(out, h);
        return 0;
    }
    Result rc2 = smGetService(out, name);
    if (R_FAILED(rc2)) {
        char what[64];
        snprintf(what, sizeof(what), "Open service %s through HEN", name);
        log_rc(what, rc);
        snprintf(what, sizeof(what), "Open service %s through SM", name);
        log_rc(what, rc2);
    }
    return rc2;
}

Result service_get(const char* name, Service** out) {
    for (u32 i = 0; i < g_cache_count; i++) {
        if (!strcmp(g_cache[i].name, name)) {
            *out = &g_cache[i].srv;
            return 0;
        }
    }
    if (g_cache_count >= sizeof(g_cache) / sizeof(g_cache[0])) return OC_ERR(OcErr_NoMemory);
    CachedService* c = &g_cache[g_cache_count];
    Result rc = service_open_fresh(name, &c->srv);
    if (R_FAILED(rc)) return rc;
    snprintf(c->name, sizeof(c->name), "%s", name);
    g_cache_count++;
    *out = &c->srv;
    return 0;
}

// FS takes paths as a 0x301-byte pointer buffer.
static void fs_path(char out[FS_MAX_PATH], const char* path) {
    memset(out, 0, FS_MAX_PATH);
    strncpy(out, path, FS_MAX_PATH - 1);
}

#define PATH_IN(p) \
    .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In | SfBufferAttr_FixedSize }, \
    .buffers = { { (p), FS_MAX_PATH } }

Result root_get_program_id(const char* path, u8 attributes, u64* out) {
    char p[FS_MAX_PATH];
    fs_path(p, path);
    return serviceDispatchInOut(&g_root, 618, attributes, *out, PATH_IN(p));
}

Result root_open_filesystem(const char* path, u8 attributes, u32 fs_type, u64 program_id, FsFileSystem* out) {
    char p[FS_MAX_PATH];
    fs_path(p, path);
    const struct { u8 attributes; u8 pad[3]; u32 type; u64 id; } in = { attributes, {0}, fs_type, program_id };
    return serviceDispatchIn(&g_root, 10, in, PATH_IN(p),
        .out_num_objects = 1, .out_objects = &out->s);
}

Result root_open_storage_by_path(const char* path, u8 attributes, u32 proxy_type, FsStorage* out) {
    char p[FS_MAX_PATH];
    fs_path(p, path);
    const struct { u8 attributes; u8 pad[3]; u32 type; } in = { attributes, {0}, proxy_type };
    return serviceDispatchIn(&g_root, 206, in, PATH_IN(p),
        .out_num_objects = 1, .out_objects = &out->s);
}

Result root_open_filesystem_with_patch(u64 program_id, u32 fs_type, FsFileSystem* out) {
    const struct { u32 type; u32 pad; u64 id; } in = { fs_type, 0, program_id };
    return serviceDispatchIn(&g_root, 7, in, .out_num_objects = 1, .out_objects = &out->s);
}

Result root_open_data_storage_by_program_id(u64 program_id, FsStorage* out) {
    return serviceDispatchIn(&g_root, 201, program_id, .out_num_objects = 1, .out_objects = &out->s);
}

Result root_open_data_storage_by_data_id(u64 data_id, u8 storage, FsStorage* out) {
    const struct { u8 storage; u8 pad[7]; u64 id; } in = { storage, {0}, data_id };
    return serviceDispatchIn(&g_root, 202, in, .out_num_objects = 1, .out_objects = &out->s);
}

Result root_register_program_index_map(const void* entries, u32 count) {
    const s32 n = (s32)count;
    return serviceDispatchIn(&g_root, 810, n,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { entries, count * 0x20 } });
}
