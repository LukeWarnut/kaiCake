#pragma once
#include "content.h"

typedef enum { SEC_META, SEC_ROMFS, SEC_EXEFS, SEC_LOGO, SEC_CONTROL, SEC_MANUAL, SEC_LEGAL } Section;
extern const char* const g_section_names[];

// One way to open a content: a package record on a storage.
typedef struct {
    u8 storage;
    Selection kind;
    const Record* rec;
    const Record* original; // SEL_DATAPATCH: the DLC record it patches
    ContentRef content;
} Candidate;

// An opened section: a RomFS-style storage or a filesystem.
typedef struct {
    bool is_storage;
    FsFileSystem fs;
    FsStorage st;
    s64 size;
    bool composed;
} Mounted;

typedef struct {
    u64 title;
    const Records* updates;
    Source* originals[256];        // base Program content per program index
    Source* original_manuals[256]; // base HtmlDocument content per program index
    Source** pool;
    size_t pool_n, pool_cap;
    // es export-rights context, kept for the whole game
    bool license_open;
    Service license;
    u64 license_apps[64];
    u32 license_app_count;
    bool account_selected;
    u8 first_account[8];
    // content paths that already had a license prepared
    char** prepared;
    size_t prepared_n;
    bool program_registry_denied;
    bool self_logged;
    bool takeover; // opening an update of the program this process runs as
    bool warned_index_map;
} GameCtx;

void game_ctx_init(GameCtx* g, u64 title, const Records* updates);
void game_ctx_free(GameCtx* g);

// Opens one section of a candidate. *src gets the resolved content, even on
// failure when resolution got that far (src->path is empty otherwise).
Result mount_open(GameCtx* g, const Candidate* c, Section section, Mounted* out, Source* src);
void mount_close(Mounted* m);
